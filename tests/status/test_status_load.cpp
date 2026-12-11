// status module — the load averages and the since-start ledger the v0.3
// dashboard renders as `backends[].tps_* / totals` and `fleet` (llmp-spec §5.3,
// status/aggregate.hpp).
//
// Two kinds of thing are pinned here, and the split is deliberate:
//
//   · The METER gets exact arithmetic at instants the test writes down.
//     Throughput owns no clock, so this is the only place "a steady fleet reads
//     true", "silence decays on its own" and "a peak is a whole second" can be
//     checked instead of asserted.
//   · The MODEL gets properties, not values: emit() stamps arrivals with
//     util::now() itself (the frozen event signature carries no time — see the
//     NOTE in model.cpp), so no unit test can place an event at a chosen
//     instant. What IS stable at that level is the relationships: the fleet's
//     average equals the sum of the backends' at any read instant (a kernel is
//     linear), a long idle reads exactly zero, and the ledger never decays.
//   · Every instant comes from ONE clock reading per case — at() freezes its
//     base, and a model case reads at an instant taken before its own traffic.
//     An identity between two reads holds only while they are exactly as far
//     apart as the arithmetic says; a fresh util::now() per instant puts the
//     test's own runtime into the answer, and on an average the kernel charges
//     for that at gap/tau. A tolerance cannot rescue that: the gap between two
//     emits is whatever the host happens to give, and the host here occasionally
//     gives milliseconds.
//
// The byte-exact /stats golden in test_status.cpp normalises these five numbers
// to RATE for the same reason: an emitted-then-read value has no stable digits
// on a runner, so a pinned float there would flicker.
#include <llmp/test/test.hpp>

#include <llmp/status/aggregate.hpp>
#include <llmp/status/events.hpp>
#include <llmp/status/model.hpp>
#include <llmp/util/time.hpp>

#include <cmath>
#include <string>
#include <vector>

using namespace llmp;          // test-only convenience (util::, test::)
using namespace llmp::status;
using llmp::util::Duration;
using llmp::util::TimePoint;

namespace {

// An instant the test owns, and the only way this file gets one: an offset from
// a base read ONCE, never a fresh reading of a clock.
//
// Whether the host's speed ends up inside the assertion is decided here. The
// decay checks below are identities — `avg(t + 60) == avg(t) · e^(-60/tau)` —
// and an identity needs the two instants to be exactly 60 s apart. A per-call
// now() makes them 60 s apart plus the wall time between the two calls, and the
// kernel charges for that gap at gap/tau relative. A 1e-6 tolerance therefore
// allows 15 µs on the 15 s window and 60 µs on the minute; two adjacent calls
// cost ~80 ns on a release build and more than 15 µs on an -O0/ASan runner that
// gets descheduled between them. That is how the silence test failed on the
// Ubuntu job — shortest window first, the other two still inside tolerance —
// while passing every macOS run: the assertion was measuring its own runtime.
TimePoint at(double secs) {
  static const TimePoint kBase = util::now();
  return kBase + std::chrono::duration_cast<Duration>(std::chrono::duration<double>(secs));
}
// A flat arrival stream: `per_s` tokens every second, starting at t0, for
// `secs`. One lump per second is the cadence llmp's throttled EvRequestProgress
// actually delivers at, so this is the shape the meter really sees.
void stream(Throughput& m, TimePoint t0, double secs, uint64_t per_s) {
  for (double t = 0.0; t < secs; t += 1.0) {
    m.add(t0 + std::chrono::duration_cast<Duration>(std::chrono::duration<double>(t)),
          per_s);
  }
}
bool near(double got, double want, double rel) {
  if (want == 0.0) return std::fabs(got) <= rel;
  return std::fabs(got - want) <= std::fabs(want) * rel;
}

// ------------------------------------------------------------------ meter ---

TEST(test_throughput_nothing_arrived_is_zero) {
  Throughput m;
  const TimePoint now = util::now();
  CHECK_EQ(m.m1(now), 0.0);
  CHECK_EQ(m.m5(now), 0.0);
  CHECK_EQ(m.m15(now), 0.0);
  CHECK_EQ(m.smooth(now), 0.0);
  CHECK_EQ(m.win(now), 0.0);
  CHECK_EQ(m.peak(), 0.0);
  // A tau this meter does not keep is not a window: 0, never the nearest one.
  CHECK_EQ(m.avg(now, 7.0), 0.0);
}

TEST(test_throughput_steady_fleet_reads_true) {
  // A fleet doing a flat 20 tok/s has to READ 20: not 12 because the estimator
  // is slow to learn, and not 200 because one chunk landed. Two effects keep the
  // reading off the continuous ideal, and both are the kernel doing what it was
  // built to do:
  //
  //   · it takes a few taus to stop missing the time BEFORE the traffic started:
  //     after L seconds of a flat stream it still misses e^-L/tau of the tail, so
  //     the longest window settles last (the stream below runs 20 000 s, some 22
  //     taus of the quarter-hour window);
  //   · a lump is credited at the instant it lands and the read is one lump later
  //     than the last arrival, so a fleet whose tokens arrive one lump per second
  //     reads R·x·e^-x/(1-e^-x) for x = Δ/tau — 3% under on the 15-second window,
  //     0.8% under on the minute, 0.06% on the quarter hour. llmp's progress
  //     events ARE lumps (one per second per stream), which is exactly what this
  //     pins instead of pretending it away.
  Throughput m;
  // 20 000 iterations take milliseconds, and the loop's own runtime is not part
  // of the quantity under test: the stream and the read share the base at()
  // froze, so the read sits exactly one lump after the last arrival.
  stream(m, at(-20000.0), 20000.0, 20);  // one lump per second, as they arrive
  const TimePoint now = at(0.0);
  CHECK(near(m.smooth(now), 20.0, 0.05));
  CHECK(near(m.m1(now), 20.0, 0.02));
  CHECK(near(m.m5(now), 20.0, 0.01));
  CHECK(near(m.m15(now), 20.0, 0.005));
  // And the residual is the closed form of the sum, not a mystery: the error is
  // O(Δ/tau) and shrinks as the window grows, which is why the headline number
  // sits on the minute and above rather than on the shortest window.
  const auto ideal = [](double tau) {
    const double x = 1.0 / tau;                        // Δ = 1 s
    return 20.0 * x * std::exp(-x) / (1.0 - std::exp(-x));
  };
  CHECK(near(m.smooth(now), ideal(Throughput::kTauSmooth), 1e-6));
  CHECK(near(m.m1(now), ideal(Throughput::kTau1), 1e-6));
  CHECK(near(m.m15(now), ideal(Throughput::kTau15), 1e-6));
  // The measured window has the lump bias too, and it is the same arithmetic
  // stated exactly: buckets are absolute whole seconds, a lump lands every second,
  // so each bucket inside the window holds EXACTLY one 20-token lump — and the
  // window's own second holds none, because the read sits one lump past the last
  // arrival. 14 buckets of 20 over a span of 14 s + however far into the current
  // second the read is: 20.0 on the nose when the read lands on a boundary, 0.7%
  // under a moment before the next one. No e^-anything, no settling time — this is
  // what "counted, not decayed" buys, and why the page's headline reads 20 within
  // a second of the fleet starting rather than after a few taus.
  const double w = m.win(now);
  CHECK_TRUE(w > 280.0 / 15.0 && w <= 280.0 / 14.0 + 1e-9);
  CHECK(near(w, 20.0, 0.01));
}

TEST(test_throughput_silence_decays_without_a_timer) {
  // Nothing ticked between the traffic and the read: the kernel decays as a
  // function of the instant READ, which is what lets llmp have no monitoring
  // thread at all. One tau of silence is EXACTLY e^-1 of the previous value —
  // same weight, more decay, so this is an identity and not a tolerance.
  Throughput m;
  stream(m, at(-600.0), 600.0, 20);  // ten minutes of a flat 20 tok/s
  CHECK(near(m.m1(at(0.0)), 20.0, 0.05));       // settled, bar the lump bias
  CHECK(near(m.m1(at(60.0)), m.m1(at(0.0)) * std::exp(-1.0), 1e-6));
  CHECK(near(m.m15(at(1800.0)), m.m15(at(0.0)) * std::exp(-2.0), 1e-6));
  // The short window is the one that gives up first — four of its taus of
  // silence leave e^-4 of a busy fleet — and it is compared with its OWN earlier
  // value: by then the 1-minute window holds a different sum, and that difference
  // is the whole point of having three numbers instead of one.
  CHECK(near(m.smooth(at(60.0)), m.smooth(at(0.0)) * std::exp(-4.0), 1e-6));
  CHECK_TRUE(m.smooth(at(60.0)) < m.m1(at(60.0)));
  // An hour of silence leaves e^-60 of the 1-minute window — arithmetically
  // nothing — while the quarter-hour window still owes the traffic it averaged.
  CHECK_TRUE(m.m1(at(3600.0)) < 1e-20);
  CHECK_TRUE(m.m15(at(3600.0)) > 0.0);
  // Far enough out and even that is exactly zero, so nobody downstream has to
  // decide for itself when "very small" has finished meaning "busy".
  CHECK_EQ(m.m1(at(1e6)), 0.0);
  CHECK_EQ(m.m15(at(1e6)), 0.0);
  CHECK_EQ(m.peak(), 20.0);  // the peak is a high-water mark: idle time, however
                             // long, never lowers it
}

TEST(test_throughput_reads_are_pure_and_never_inflate) {
  Throughput m;
  stream(m, at(-30.0), 30.0, 10);
  const TimePoint read = at(0.0);
  const double first = m.m5(read);
  CHECK_EQ(m.m5(read), first);            // a reader cannot move the number
  // Asking about an instant before the last arrival gets the undecayed value,
  // never an inflated one: the decay is one-directional whichever way a reader's
  // clock goes (the fake clock in tests steps, and a snapshot may be rendered at
  // a stamp older than the newest event).
  CHECK_EQ(m.m5(at(-25.0)), m.m5(at(-5.0)));
  CHECK_TRUE(m.m5(at(-25.0)) >= first);
  CHECK_TRUE(m.m5(at(120.0)) <= first);   // and time only ever takes it down
}

TEST(test_throughput_peak_counts_whole_seconds) {
  // "Peak tokens/s" is a tokens-per-SECOND claim, so the buckets are a second
  // wide and the divisor is the bucket's WIDTH — never the elapsed time the
  // tokens happened to take. 100 tokens flushed in 6 ms are a burst of 16 000
  // tok/s for 6 ms and a peak of 100 tok/s for the second that holds them: the
  // flush is what a network does, the second is what the number claims.
  Throughput flush;
  flush.add(at(0.0), 60);
  flush.add(at(0.0) + std::chrono::milliseconds(6), 40);
  CHECK_EQ(flush.peak(), 100.0);

  Throughput m;
  const TimePoint t0 = at(0.0);
  m.add(t0, 100);
  m.add(t0 + std::chrono::milliseconds(10), 100);
  CHECK_EQ(m.peak(), 200.0);   // the open bucket reads as the tokens it holds...
  m.add(t0 + std::chrono::seconds(2), 40);  // ...closed by the next arrival a
  CHECK_EQ(m.peak(), 200.0);               // bucket later: 200 stands
  m.add(t0 + std::chrono::milliseconds(2600), 270);  // the second from +2 s now
  CHECK_EQ(m.peak(), 310.0);               // holds 310 and wins
  m.add(t0 + std::chrono::seconds(9), 1);  // closes it; nothing beat 310
  CHECK_EQ(m.peak(), 310.0);

  // The trailing bucket is a FLOOR, and saying so is the honest half of the
  // claim: the second a stream ends in is never closed by a later token, so its
  // 310 tokens count as 310 tok/s rather than the 517 that 0.6 s really held.
  // Under-counting a peak needs a stream to stop mid-second; overstating one
  // needs only a flush, which is the common case.
  Throughput ends;
  ends.add(t0, 310);
  ends.add(t0 + std::chrono::milliseconds(600), 0);  // a Done that streamed all
  CHECK_EQ(ends.peak(), 310.0);
}

TEST(test_throughput_a_zero_arrival_opens_no_bucket) {
  // A Done that streamed everything adds nothing to the meter — and must not
  // open a bucket that would then read as a peak of 0 tokens per second forever.
  Throughput m;
  m.add(at(0.0), 0);
  m.add(at(1.0), 0);
  CHECK_EQ(m.peak(), 0.0);
  CHECK_EQ(m.m1(at(0.0)), 0.0);
}

TEST(test_throughput_measured_window_stops_when_the_traffic_does) {
  // THE reason the page plots this and not the kernel: a kernel still draws a busy
  // fleet long after it went quiet (37% of it at one tau, 5% at three, never zero),
  // which is what a load average is for and what a plot of "what happened" is not.
  // Six hundred seconds of a flat 20 tok/s, then silence: the last lump is 16
  // seconds before the read, so it has left the window and the window reads EXACTLY
  // zero — while the smoothed figure beside it still prints a third of a fleet that
  // stopped. Both ends are the frozen base, so this is arithmetic and not a race
  // with a wall clock.
  Throughput m;
  stream(m, at(-615.0), 600.0, 20);  // lumps from -615 s to -16 s
  const TimePoint now = at(0.0);
  CHECK_EQ(m.win(now), 0.0);
  CHECK_TRUE(m.smooth(now) > 5.0);  // still 6.9: e^-(16/15) of busy, still decaying
  CHECK(near(m.m1(now), 20.0 * std::exp(-16.0 / 60.0), 0.05));
  CHECK_EQ(m.peak(), 20.0);         // and the peak never decays: three figures,
                                    // three different questions (aggregate.hpp)
  // The edge is an integer, so there is nothing to argue about: the whole second
  // 15 back is inside the window, the one 16 back is out.
  Throughput edge;
  edge.add(at(-15.0), 140);
  CHECK_EQ(edge.win(now), 140.0 / 15.0);
  Throughput gone;
  gone.add(at(-16.0), 140);
  CHECK_EQ(gone.win(now), 0.0);
}

TEST(test_throughput_measured_window_spreads_a_burst_and_leaves) {
  // A burst is not a rate the fleet ever held, and a window says so without
  // inventing one: 300 tokens in an instant are 20 tok/s for the next 15 seconds
  // and nothing after that — held flat, then gone, a shape a reader can trace back
  // to a request. A kernel starting at the same figure is down to 13.5 a tau later
  // and still counting two minutes on, which is the tail this replaced; `peak`
  // beside it is where the 300 itself lives.
  Throughput m;
  m.add(at(-1.0), 300);
  CHECK_EQ(m.win(at(0.0)), 20.0);
  CHECK_EQ(m.win(at(13.0)), 20.0);  // the bucket is inside the window ...
  CHECK_EQ(m.win(at(14.0)), 20.0);  // ... through its last whole second ...
  CHECK_EQ(m.win(at(15.0)), 0.0);   // ... then exactly 0, with no tail to threshold
  CHECK_EQ(m.peak(), 300.0);        // the burst is not lost, it is another field
  // Reads are pure: nothing here may move the next reader, which is what lets one
  // snapshot serve an SSE tick, a console line and a curl at the same instant.
  const TimePoint read = at(3.0);
  CHECK_EQ(m.win(read), m.win(read));
  CHECK_EQ(m.win(read), m.win(at(3.0)));
  CHECK_EQ(m.win(read), 20.0);
  // And a reader whose clock sits before the newest arrival sees the window it
  // covers — here, a second before the traffic, nothing — never a sum inflated by
  // looking early.
  CHECK_EQ(m.win(at(-2.0)), 0.0);
}


TEST(test_throughput_fleet_is_the_sum_of_the_backends) {
  // Linearity: the kernel of a sum is the sum of the kernels, so a fleet figure
  // computed from the fleet's own arrivals and one computed by adding backends
  // cannot drift apart at any read instant. This is why the dashboard may add
  // per-backend numbers in a browser and still agree with llmp's own `fleet`.
  Throughput a, b, both;
  const TimePoint t0 = at(-120.0);
  for (double t = 0.0; t < 120.0; t += 1.0) {
    const TimePoint when =
        t0 + std::chrono::duration_cast<Duration>(std::chrono::duration<double>(t));
    const uint64_t na = static_cast<uint64_t>(7 + (t > 60 ? 13 : 0));  // a lumpy
    const uint64_t nb = static_cast<uint64_t>(t < 90 ? 25 : 0);        // fleet
    a.add(when, na);
    b.add(when, nb);
    both.add(when, na + nb);
    // The measured window is linear for a different reason than the kernels are —
    // they are memoryless, this one keeps buckets — so it is checked here, at the
    // newest instant, which is where a bounded meter can be read (see its
    // declaration: 17 seconds of buckets, not a history). Read this way it walks
    // every bucket boundary, the whole-second 17-slot wrap, and the moment b stops
    // contributing, 120 times: absolute bucket ids are what make the sums agree.
    CHECK(near(both.win(when), a.win(when) + b.win(when), 1e-12));
  }
  for (const double tau : {Throughput::kTauSmooth, Throughput::kTau1,
                           Throughput::kTau5, Throughput::kTau15}) {
    for (const double at_s : {-30.0, 0.0, 90.0, 900.0}) {
      const TimePoint now = at(at_s);
      CHECK(near(both.avg(now, tau), a.avg(now, tau) + b.avg(now, tau), 1e-12));
    }
  }
  // And a window past the traffic, on all three meters: the sum of nothing is the
  // nothing of the sums, and neither the page's `fleet.tps_15s` nor a browser
  // adding per-backend figures may keep showing load that stopped.
  for (const double at_s : {20.0, 900.0}) {
    const TimePoint now = at(at_s);
    CHECK_EQ(both.win(now), 0.0);
    CHECK_EQ(a.win(now) + b.win(now), 0.0);
  }
  // The peak is NOT linear: the fleet's busiest second is not each backend's
  // busiest second at once, which is why the model keeps its own meter.
  Throughput p1, p2;
  p1.add(at(0.0), 100);
  p1.add(at(5.0), 1);
  p2.add(at(2.0), 200);
  p2.add(at(5.0), 1);
  CHECK_TRUE(p1.peak() + p2.peak() > std::fmax(p1.peak(), p2.peak()));
}

// ------------------------------------------------------------- the ledger ---

TEST(test_ledger_counts_the_upstreams_own_numbers) {
  StatusModel m;
  m.emit(EvRequestStart{"pA1b2C3dXe", "jaguar", "chat", true, 2048});
  m.emit(EvRequestProgress{"pA1b2C3dXe", "jaguar", 40});
  m.emit(EvRequestDone{"pA1b2C3dXe", "jaguar", 200, Duration{500}, Duration{4000},
                       80, 25.0, false, false, false,
                       /*prompt_n=*/200, /*prompt_ms=*/100.0, /*cache_n=*/120});
  const StatusModel::Snapshot s = m.snapshot(util::now());
  REQUIRE(s.backends.size() == 1);
  const Totals& t = s.backends[0].totals;
  CHECK_EQ(t.requests, uint64_t{1});
  CHECK_EQ(t.requests_timed, uint64_t{1});
  CHECK_EQ(t.tokens_out, uint64_t{80});     // the Done's total, not the delta
  // prompt_n = 200 EVALUATED, cache_n = 120 served from cache: the client's
  // prompt was 320 tokens and 120 of them were not recomputed. Siblings, not a
  // part and a whole (modules/perf.md §5) — the first version of this ledger
  // divided 120 by 200 and printed 60%, and on a warm fleet, where prompt_n is 0,
  // it printed numbers past 100%.
  CHECK_EQ(t.tokens_in, uint64_t{320});
  CHECK_EQ(t.tokens_cached, uint64_t{120});
  CHECK(near(t.cache_hit(), 120.0 / 320.0, 1e-12));
  CHECK_TRUE(t.cache_hit() <= 1.0);  // a hit rate that cannot exceed 1 by shape
  CHECK(near(t.head_avg_s(), 0.5, 1e-12));  // 500 ms in seconds
  // The whole prompt is priced, but SPLIT BY RATE: the 200 tokens that were
  // evaluated at $1.50/M, the 120 served from cache at the $0.15/M cache-read
  // rate, completions at $5.00/M. The quote is what an API that bills cache
  // actually charges; a cache figure that changed nothing in the dollars was
  // not a quote, it was the cold price wearing a warm label.
  CHECK(near(Cost::usd_priced(t),
             200.0 * 1.5e-6 + 120.0 * 0.15e-6 + 80.0 * 5e-6, 1e-12));
  CHECK_EQ(t.peak_active, int64_t{1});
}

TEST(test_ledger_unknown_is_not_zero) {
  // A backend that sends no response timings (older llama-server, a proxy in
  // front of one) has not served 0 prompt tokens. requests_timed is the coverage
  // figure that makes the rest of the ledger readable rather than flattering.
  StatusModel m;
  m.emit(EvRequestStart{"pOne", "old", "chat", true, 10});
  m.emit(EvRequestDone{"pOne", "old", 200, Duration{0}, Duration{100}, 5, 50.0,
                       false, false, false, -1, -1.0, -1});
  const StatusModel::Snapshot snap = m.snapshot(util::now());
  const Totals& t = snap.backends[0].totals;  // the Snapshot is NAMED: t is read
                                              // on the following lines, so a
                                              // reference into the temporary
                                              // snapshot() returns would dangle
  CHECK_EQ(t.requests, uint64_t{1});
  CHECK_EQ(t.requests_timed, uint64_t{0});
  CHECK_EQ(t.tokens_in, uint64_t{0});
  CHECK_EQ(t.cache_hit(), -1.0);   // unknown, and rendered "?"
  CHECK_EQ(t.head_avg_s(), -1.0);  // no head stamp → never measured
  CHECK_EQ(t.tokens_out, uint64_t{5});  // completion tokens are always known
}

TEST(test_ledger_a_warm_prompt_is_a_full_prompt) {
  // The case that produced a 3243% hit rate on a real fleet: llama.cpp answers a
  // warm turn with prompt_n = 0 — it evaluated nothing — and a large cache_n. As a
  // fraction of the evaluated count that is a division by (nearly) nothing; as a
  // fraction of the prompt asked for it is what it looks like from the client,
  // which is 100%. And the ledger still prices the prompt, because the operator
  // sent it.
  StatusModel m;
  m.emit(EvRequestStart{"pWarm", "jaguar", "chat", true, 10});
  m.emit(EvRequestDone{"pWarm", "jaguar", 200, Duration{10}, Duration{200}, 20,
                       200.0, false, false, false,
                       /*prompt_n=*/0, /*prompt_ms=*/0.0, /*cache_n=*/4000});
  const StatusModel::Snapshot s = m.snapshot(util::now());
  REQUIRE(s.backends.size() == 1);
  const Totals& t = s.backends[0].totals;
  CHECK_EQ(t.requests_timed, uint64_t{1});  // timings arrived: prompt_n = 0 is an
                                            // answer, not an absence
  CHECK_EQ(t.tokens_in, uint64_t{4000});
  CHECK_EQ(t.tokens_cached, uint64_t{4000});
  CHECK(near(t.cache_hit(), 1.0, 1e-12));
  // The fully warm prompt: every token at the cache-read rate, so the quote is
  // a tenth of the cold price — exactly the discount this figure used to refuse
  // to make while claiming to be comparable to a hosted invoice.
  CHECK(near(Cost::usd_priced(t), 4000.0 * 0.15e-6 + 20.0 * 5e-6, 1e-12));
  // And a cache miss on the same backend reads 0%, not unknown: `cache_hit = -1`
  // is reserved for a backend that never reported timings at all.
  m.emit(EvRequestStart{"pCold", "jaguar", "chat", true, 10});
  m.emit(EvRequestDone{"pCold", "jaguar", 200, Duration{10}, Duration{200}, 20,
                       200.0, false, false, false, 4000, 800.0, 0});
  const StatusModel::Snapshot s2 = m.snapshot(util::now());
  const Totals& both = s2.backends[0].totals;
  CHECK_EQ(both.tokens_in, uint64_t{8000});
  CHECK_EQ(both.tokens_cached, uint64_t{4000});
  CHECK(near(both.cache_hit(), 0.5, 1e-12));
}

TEST(test_ledger_counts_each_request_once) {
  // Progress is cumulative and Done repeats the running total; a one-shot
  // response emits no Progress at all. Both shapes must land as ONE request with
  // its own token count — the ledger is the one place the page is allowed to
  // claim an exact number.
  StatusModel m;
  // ONE read instant, taken BEFORE the traffic. emit() stamps events with the
  // real clock (the signature carries no time), so a reading taken afterwards
  // sits that much past the last arrival and has already decayed by whatever the
  // host's speed was — that, not the arithmetic, is what made a tight expectation
  // on the window flicker here under load. An instant at or before the newest
  // arrival reads the undecayed sum instead (the decayed() guard, the same
  // promise the page leans on when it renders a snapshot older than the newest
  // event), so nothing below depends on how long the six emits took.
  const TimePoint read_at = util::now();
  m.emit(EvRequestStart{"pStream", "a", "chat", true, 10});
  m.emit(EvRequestProgress{"pStream", "a", 30});
  m.emit(EvRequestProgress{"pStream", "a", 70});
  m.emit(EvRequestDone{"pStream", "a", 200, Duration{10}, Duration{1000}, 70, 70.0,
                       false, false, false, 100, 10.0, 0});
  m.emit(EvRequestStart{"pOneshot", "a", "completion", false, 20});
  m.emit(EvRequestDone{"pOneshot", "a", 200, Duration{20}, Duration{400}, 60, 150.0,
                       false, false, false, 50, 5.0, 50});
  const StatusModel::Snapshot s = m.snapshot(read_at);
  const Totals& t = s.backends[0].totals;
  CHECK_EQ(t.requests, uint64_t{2});
  CHECK_EQ(t.tokens_out, uint64_t{130});
  CHECK_EQ(t.tokens_in, uint64_t{200});      // 100 + 0 from the stream, 50 + 50
                                             // from the one-shot
  CHECK_EQ(t.tokens_cached, uint64_t{50});   // its cached half, exactly once
  CHECK_EQ(s.fleet_totals.requests, uint64_t{2});
  CHECK_EQ(s.fleet_totals.tokens_out, uint64_t{130});
  CHECK(near(t.head_avg_s(), 0.015, 1e-9));  // (10 ms + 20 ms) / 2
  // The meter was fed each arrival exactly once: 30 + 40 from the stream (its
  // Done repeats the running total, so it adds nothing) and 60 from the one-shot
  // that never streamed. The EXACT statement of that is the peak: a bucket is
  // divided by its own width, not by elapsed time, so 130 tokens arriving inside
  // one bucket read 130 tok/s however long those six emits took — a wall clock
  // can only move them into a second bucket, which is the field's own meaning
  // rather than a tolerance on it. And a miscount is a different number: a Done
  // counted twice would read 200, a Progress treated as a new total 100.
  CHECK_EQ(s.backends[0].rate.peak, 130.0);
  // The window gets the one-sided promise it can always honour: an average never
  // reads MORE than the tokens that arrived. Its other direction is a function
  // of how long the six emits took, which is a property of the host, not of the
  // code under test — exact arithmetic on a window is pinned at the meter level
  // above, where both ends of every identity are instants the test owns.
  CHECK_TRUE(s.backends[0].rate.m1 <= 130.0 / 60.0);
}

TEST(test_peak_active_sees_bursts_the_snapshot_missed) {
  // Every request finished before anyone looked, and the peak still says two:
  // concurrency is counted at the admit, not sampled at the read.
  StatusModel m;
  for (const char* sess : {"pOne", "pTwo"}) {
    m.emit(EvRequestStart{sess, "jaguar", "chat", true, 10});
  }
  for (const char* sess : {"pOne", "pTwo"}) {
    m.emit(EvRequestDone{sess, "jaguar", 200, Duration{10}, Duration{10}, 1, 100.0,
                         false, false, false, -1, -1.0, -1});
  }
  const StatusModel::Snapshot s = m.snapshot(util::now());
  CHECK_EQ(s.backends[0].active, 0);   // nothing in flight at the read...
  CHECK_EQ(s.backends[0].totals.peak_active, int64_t{2});  // ...was never true
  CHECK_EQ(s.fleet_totals.peak_active, int64_t{2});
}

TEST(test_restarts_of_a_session_do_not_inflate_the_peak) {
  // Start REPLACES a stale live entry rather than growing the map, so the fleet
  // peak is the peak of live.size() — the very number /stats reports as
  // requests_in_flight — and not of a request counter.
  StatusModel m;
  m.emit(EvRequestStart{"pSame", "a", "chat", true, 10});
  m.emit(EvRequestStart{"pSame", "a", "chat", true, 10});  // no Done between
  const StatusModel::Snapshot s = m.snapshot(util::now());
  CHECK_EQ(s.in_flight, 1);
  CHECK_EQ(s.fleet_totals.peak_active, int64_t{1});
  // Both sides read 1: the peak counts LIVE REQUESTS (keyed by session), not
  // admits, so the second Start is the same request arriving again — which is
  // what makes the per-backend figure comparable with the `slots x/y` the same
  // card shows, and with requests_in_flight at the root.
  CHECK_EQ(s.backends[0].totals.peak_active, int64_t{1});
}

// The row is looked up by name because a positional read of `backends[]` says
// nothing about why the two entries are in that order (snapshot() sorts by
// name), and this case is about WHICH backend the busy slot is claimed on.
namespace {
const StatusModel::BackendSnap& row(const StatusModel::Snapshot& s,
                                    const std::string& name) {
  for (const auto& b : s.backends)
    if (b.name == name) return b;
  static const StatusModel::BackendSnap none{};
  return none;
}
}  // namespace

TEST(test_a_retried_attempt_leaves_no_busy_slot) {
  // §7.3 emits `EvRequestStart` PER ATTEMPT and `EvRequestDone` ONCE, so a
  // failover's event trace is Start → Start → Done. A per-backend `active`
  // mirrored from those two as a +/- pair therefore kept the difference: the
  // backend that refused the connection claimed one busy slot for the rest of
  // the process's life while carrying no traffic at all (#14) — and §7.3 makes
  // that normal operation, not an incident corner, because any transport
  // failure before the response head takes that path. `active` is counted from
  // the session-keyed live map at the read instead, exactly the way
  // totals.peak_active above already is.
  StatusModel m;
  m.emit(EvRequestStart{"pRetry", "flaky", "chat", true, 10});  // attempt 1
  m.emit(EvRequestStart{"pRetry", "solid", "chat", true, 10});  // the retry
  {
    const StatusModel::Snapshot mid = m.snapshot(util::now());
    // And the failover stays VISIBLE, which is why the events were not simply
    // paired up instead: the single live row moved to the backend now actually
    // running the request, so the page says where the request went, and the
    // backend it left shows the truth — nothing.
    REQUIRE(mid.live.size() == 1);
    CHECK_EQ(mid.live[0].backend, std::string("solid"));
    CHECK_EQ(row(mid, "flaky").active, 0);
    CHECK_EQ(row(mid, "solid").active, 1);
    CHECK_EQ(mid.in_flight, 1);
  }
  m.emit(EvRequestDone{"pRetry", "solid", 200, Duration{10}, Duration{10}, 4, 40.0,
                       false, false, true, -1, -1.0, -1});  // retried, Done once
  {
    const StatusModel::Snapshot after = m.snapshot(util::now());
    CHECK_EQ(row(after, "flaky").active, 0);  // the #14 residue: was 1, forever
    CHECK_EQ(row(after, "solid").active, 0);
    CHECK_EQ(after.in_flight, 0);
    CHECK_EQ(row(after, "flaky").totals.requests, uint64_t{0});  // never served it
    CHECK_EQ(row(after, "solid").totals.requests, uint64_t{1});  // once, on Done
  }

  // Repeated failovers must not accumulate either — the drift was per retried
  // request, so a property pinned once is worth pinning for a row of them. And
  // while they run, the per-backend counts add up to the number at the root.
  StatusModel fleet;
  for (int i = 0; i < 5; ++i) {
    const std::string sess = "p" + std::to_string(i);
    fleet.emit(EvRequestStart{sess, "flaky", "chat", true, 10});
    fleet.emit(EvRequestStart{sess, "solid", "chat", true, 10});
    fleet.emit(EvRequestDone{sess, "solid", 200, Duration{10}, Duration{10}, 4,
                             40.0, false, false, true, -1, -1.0, -1});
  }
  fleet.emit(EvRequestStart{"pHeld", "flaky", "chat", true, 10});  // one running
  {
    const StatusModel::Snapshot s = fleet.snapshot(util::now());
    CHECK_EQ(row(s, "flaky").active, 1);
    CHECK_EQ(row(s, "solid").active, 0);
    int64_t sum = 0;
    for (const auto& b : s.backends) sum += b.active;
    CHECK_EQ(sum, static_cast<int64_t>(s.in_flight));  // §5.3: same definition
  }
}

TEST(test_fleet_average_is_the_sum_of_the_backends) {
  // The relationship test the model level CAN pin exactly: both sides are read
  // at one instant, and the kernel is linear, so llmp's own fleet numbers and
  // what a browser gets by adding the backends' agree to the last digit.
  StatusModel m;
  for (int i = 0; i < 40; ++i) {
    m.emit(EvRequestProgress{"pA", "alpha", static_cast<uint64_t>(i + 1)});
    m.emit(EvRequestProgress{"pB", "beta", static_cast<uint64_t>(2 * (i + 1))});
  }
  const StatusModel::Snapshot s = m.snapshot(util::now());
  REQUIRE(s.backends.size() == 2);
  const auto sum = [](const std::vector<StatusModel::BackendSnap>& bs,
                      double StatusModel::RateSnap::*f) {
    double out = 0.0;
    for (const auto& b : bs) out += b.rate.*f;
    return out;
  };
  CHECK(near(s.fleet_rate.smooth, sum(s.backends, &StatusModel::RateSnap::smooth),
             1e-9));
  CHECK(near(s.fleet_rate.m1, sum(s.backends, &StatusModel::RateSnap::m1), 1e-9));
  CHECK(near(s.fleet_rate.m5, sum(s.backends, &StatusModel::RateSnap::m5), 1e-9));
  CHECK(near(s.fleet_rate.m15, sum(s.backends, &StatusModel::RateSnap::m15), 1e-9));
}

TEST(test_idle_fleet_reads_zero_and_the_ledger_does_not_decay) {
  // An hour from now the load numbers are exactly zero — nobody had to tick for
  // that. The counters are not a window and must not evaporate with it: money
  // saved is a claim about work that happened.
  StatusModel m;
  m.emit(EvRequestStart{"pA", "a", "chat", true, 10});
  m.emit(EvRequestProgress{"pA", "a", 100});
  m.emit(EvRequestDone{"pA", "a", 200, Duration{10}, Duration{1000}, 100, 100.0,
                       false, false, false, 1000, 10.0, 500});
  // ONE real-clock instant for all three reads, taken after the emits. emit()
  // stamps events with util::now() itself — the event signature carries no time —
  // so a snapshot's distance from the traffic is only knowable relative to a
  // reading of that same clock, and taking the reading ONCE is what makes the
  // next two snapshots exactly an hour and exactly eleven days after the traffic
  // rather than that plus the test's own runtime.
  const TimePoint busy_at = util::now();
  const StatusModel::Snapshot busy = m.snapshot(busy_at);
  CHECK_TRUE(busy.backends[0].rate.m1 > 0.0);
  // An hour on, each window has decayed by exactly the ratio of its tau: the
  // 1-minute one by e^-60 (arithmetically gone), the 15-minute one by only
  // e^-4, which is what an average over fifteen minutes owes a fleet that was
  // busy an hour ago. Nothing ticked to make this happen — the kernel decays as
  // a function of the instant read.
  const StatusModel::Snapshot hour = m.snapshot(busy_at + std::chrono::hours(1));
  CHECK(near(hour.backends[0].rate.m1, busy.backends[0].rate.m1 * std::exp(-60.0),
             1e-6));
  CHECK(near(hour.backends[0].rate.m15,
             busy.backends[0].rate.m15 * std::exp(-4.0), 1e-6));
  CHECK_TRUE(hour.backends[0].rate.m1 < 1e-20);
  // Far enough out and they are EXACTLY zero: an idle fortnight is not a slow
  // fleet, and the page never has to decide when "very small" means idle.
  const StatusModel::Snapshot gone = m.snapshot(busy_at + std::chrono::seconds(1000000));
  CHECK_EQ(gone.backends[0].rate.smooth, 0.0);
  CHECK_EQ(gone.backends[0].rate.m1, 0.0);
  CHECK_EQ(gone.backends[0].rate.m15, 0.0);
  CHECK_EQ(gone.fleet_rate.m5, 0.0);
  // The ledger is not a window: the priced quote describes work that happened,
  // so it does not evaporate with the traffic that produced it.
  CHECK_EQ(gone.backends[0].totals.tokens_out, busy.backends[0].totals.tokens_out);
  CHECK_EQ(gone.fleet_totals.tokens_in, busy.fleet_totals.tokens_in);
  // A peak is a high-water mark: idle time does not lower it.
  CHECK_EQ(gone.backends[0].rate.peak, busy.backends[0].rate.peak);
  CHECK_TRUE(gone.backends[0].rate.peak > 0.0);
}

TEST(test_backends_that_never_spoke_are_quiet_not_absent) {
  // A configured backend with no traffic has no mirror at all. It must still
  // render zeros rather than missing fields — a fleet of three where two are
  // idle is a fact the page has to be able to draw.
  StatusModel m;
  m.emit(EvRequestStart{"pA", "alpha", "chat", true, 10});
  m.emit(EvRequestDone{"pA", "alpha", 200, Duration{10}, Duration{10}, 1, 100.0,
                       false, false, false, 1, 1.0, 0});
  const StatusModel::Snapshot s = m.snapshot(util::now());
  REQUIRE(s.backends.size() == 1);
  CHECK_EQ(s.backends[0].name, std::string("alpha"));
  CHECK_TRUE(s.backends[0].rate.peak > 0.0);
  // beta exists only as a gauge row, so the merge leaves it at its defaults.
  StatusModel::Snapshot s2 = m.snapshot(util::now());
  StatusModel::BackendSnap beta{};
  beta.name = "beta";
  s2.backends.push_back(beta);
  CHECK_EQ(s2.backends.back().totals.requests, uint64_t{0});
  CHECK_EQ(s2.backends.back().rate.m1, 0.0);
  CHECK_EQ(s2.backends.back().totals.cache_hit(), -1.0);
}

TEST(test_cost_is_the_rate_it_claims) {
  // The number on the page says "at $1.50/M in, $5.00/M out"; this is the other
  // half of that sentence, and the doc line that prints it has to agree.
  Totals t;
  t.tokens_in = 1'000'000;
  t.tokens_out = 1'000'000;
  CHECK(near(Cost::usd_priced(t), Cost::kUsdPerMPrompt + Cost::kUsdPerMCompletion,
             1e-12));
  CHECK(near(Cost::usd_priced(t), 6.5, 1e-12));
  CHECK_EQ(Cost::usd_priced(Totals{}), 0.0);
  // The cache-read rate is a fixed RATIO of the prompt rate (one assumption,
  // not two that can drift), and a fully warm million reads as its tenth.
  CHECK(near(Cost::kUsdPerMCacheRead, Cost::kUsdPerMPrompt * 0.10, 1e-12));
  Totals warm;
  warm.tokens_in = 1'000'000;
  warm.tokens_cached = 1'000'000;
  CHECK(near(Cost::usd_priced(warm), Cost::kUsdPerMCacheRead, 1e-12));
  // And the clamp: `cached` is a subset of `tokens_in` by the ledger's own
  // construction (cache_n is always inside its own prompt), so this input is
  // unreachable from honest counters — the clamp exists only so a lying or
  // corrupt upstream cannot push the quote negative, which is the one failure
  // direction arithmetic alone cannot see.
  Totals lie;
  lie.tokens_in = 100;
  lie.tokens_cached = 500;
  CHECK(near(Cost::usd_priced(lie), 100.0 * 0.15e-6, 1e-12));
  CHECK_CONTAINS(std::string(Cost::kBasis), "1.50");
  CHECK_CONTAINS(std::string(Cost::kBasis), "5.00");
  CHECK_CONTAINS(std::string(Cost::kBasis), "0.15/M cache read");
}

}  // namespace

TEST_MAIN()
