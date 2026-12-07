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

  void add(util::TimePoint t, uint64_t tokens);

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

  // Σ n_i·e^-(t_last - t_i)/tau, the kernel of every arrival so far.
  struct Window {
    double tau;
    double w = 0.0;
  };
  Window wins_[4] = {{kTauSmooth, 0.0}, {kTau1, 0.0}, {kTau5, 0.0}, {kTau15, 0.0}};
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
  uint64_t tokens_in = 0;       // prompt tokens, requests_timed only
  uint64_t tokens_out = 0;      // completion tokens (SSE events while streaming)
  uint64_t tokens_cached = 0;   // of those prompt tokens, served from cache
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
  // Prompt tokens that did not have to be recomputed, as a fraction of the
  // prompt tokens we were told about. -1 when nothing reported timings.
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
// The "money saved" basis. One pair of numbers, printed beside every figure
// that uses it, and deliberately NOT a command line flag: two operators
// comparing two dashboards have to be comparing the same assumption, and a flag
// is how two boxes silently start printing different dollars. When a --cost
// override is actually wanted, this is the one place that has to learn about it.
//
// $1.50 per million prompt tokens and $5.00 per million completion tokens is the
// middle of the December 2026 band for a generally-available hosted API (the
// tracked medians across the major providers sit near $1.38 in / $5 out) — not
// the cheapest small-model tier and not a flagship. It says "what this would
// have cost rented at a mid-tier API", which is the comparison a local fleet is
// actually making, and it is a rate, not a vendor claim.
// ---------------------------------------------------------------------------
struct Cost {
  static constexpr double kUsdPerMPrompt = 1.50;
  static constexpr double kUsdPerMCompletion = 5.00;
  static constexpr const char* kBasis =
      "mid-tier hosted API, Dec 2026 ($1.50/M prompt, $5.00/M completion)";

  // Prompt tokens already served from the backend's cache are NOT discounted:
  // rented APIs bill cached input at a fraction of the rate, but the saving this
  // figure makes is local-vs-rented, and billing a cache hit at full price is
  // the conservative side of a number that can only ever be an estimate.
  static double usd_saved(const Totals& t) {
    return static_cast<double>(t.tokens_in) * kUsdPerMPrompt / 1e6 +
           static_cast<double>(t.tokens_out) * kUsdPerMCompletion / 1e6;
  }
};

}  // namespace llmp::status
