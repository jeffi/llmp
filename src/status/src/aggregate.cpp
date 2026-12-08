#include <llmp/status/aggregate.hpp>

#include <algorithm>
#include <cmath>

namespace llmp::status {
namespace {

// e^-(elapsed/tau), with no decay for a zero or negative gap. Long gaps
// underflow to exactly 0, which is the right answer: a day of silence is not a
// very slow fleet.
double decayed(double weight, double elapsed_s, double tau_s) {
  if (weight == 0.0 || elapsed_s <= 0.0 || tau_s <= 0.0) return weight;
  return weight * std::exp(-elapsed_s / tau_s);
}

double seconds_since(util::TimePoint from, util::TimePoint to) {
  return std::chrono::duration<double>(to - from).count();
}

constexpr long long kNsPerSecond = 1'000'000'000LL;

// Floor-modulo. The steady clock is uptime-relative and positive on every
// platform llmp runs on, and a negative epoch would still have to land on a
// valid bucket slot rather than reading off the end of an array.
long long floor_mod(long long a, long long m) {
  const long long r = a % m;
  return r < 0 ? r + m : r;
}

// Which whole-second bucket an instant belongs to, on an ABSOLUTE scale: the
// open second of the clock, not of the meter. Two Throughput instances therefore
// file the same arrival under the same bucket id, which is what makes
// Throughput::win linear across meters (see its declaration).
long long open_second(util::TimePoint t) {
  const long long ns =
      std::chrono::duration_cast<std::chrono::nanoseconds>(t.time_since_epoch())
          .count();
  return (ns - floor_mod(ns, kNsPerSecond)) / kNsPerSecond;  // floor division
}

}  // namespace

int Throughput::slot_of(long long sec) {
  return static_cast<int>(floor_mod(sec, kWinSlots));
}

void Throughput::advance(util::TimePoint t) {
  if (!seen_) {
    seen_ = true;
    last_ = t;
    return;
  }
  // Same stamp (two events on one clock tick) or a clock that stepped back:
  // nothing to decay, and the tokens still count at `last_`.
  if (t <= last_) return;
  const double dt = seconds_since(last_, t);
  for (Window& w : wins_) w.w = decayed(w.w, dt, w.tau);
  last_ = t;
}

void Throughput::add(util::TimePoint t, uint64_t tokens) {
  advance(t);
  if (tokens == 0) return;  // a Done that streamed everything: nothing arrived
  const double n = static_cast<double>(tokens);
  for (Window& w : wins_) w.w += n;
  // The measured window's bucket. Absolute second, so this arrival and the
  // fleet meter's copy of it land on the same slot of the same index.
  const long long sec = open_second(t);
  WinBucket& wb = secs_[slot_of(sec)];
  if (wb.sec != sec) {  // a slot left over from a minute nobody was reading:
    wb.sec = sec;       // reuse it, do not add to it
    wb.tokens = 0;
  }
  wb.tokens += tokens;
  if (!bucket_open_) {
    bucket_open_ = true;
    bucket_ = t;
    bucket_tokens_ = tokens;
    return;
  }
  if (seconds_since(bucket_, t) >= kPeakBucketS) {
    // The open bucket ran for at least a bucket's width, so tokens/bucket is a
    // rate it held; the time in between was quiet, and quiet never wins a max.
    peak_ = std::max(peak_, static_cast<double>(bucket_tokens_) / kPeakBucketS);
    bucket_ = t;
    bucket_tokens_ = tokens;
  } else {
    bucket_tokens_ += tokens;
  }
}

double Throughput::avg(util::TimePoint now, double tau_s) const {
  if (!seen_ || tau_s <= 0.0) return 0.0;
  const double dt = seconds_since(last_, now);  // ≤ 0 ⇒ no decay (see header)
  for (const Window& w : wins_)
    if (w.tau == tau_s) return decayed(w.w, dt, tau_s) / tau_s;
  return 0.0;  // not a window this meter keeps
}

double Throughput::win(util::TimePoint now) const {
  // The kWinSeconds whole seconds BEFORE the one `now` stands in. Nothing is ever
  // cleared: a bucket counts exactly when it is stamped with the second being
  // read, so silence needs no timer and no housekeeping, it simply stops being
  // selected — and a window past the last arrival the sum is exactly 0, which is
  // the whole reason the page plots this instead of a kernel.
  const long long open = open_second(now);
  uint64_t tokens = 0;
  for (int i = 1; i <= kWinSeconds; ++i) {
    const long long sec = open - i;
    const WinBucket& wb = secs_[slot_of(sec)];
    if (wb.sec == sec) tokens += wb.tokens;
  }
  // A constant divisor, and the reason the open second is left out: the numerator
  // is then always exactly kWinSeconds seconds of arrivals, so a steady rate reads
  // its own value with no bias at any read instant.
  return static_cast<double>(tokens) / static_cast<double>(kWinSeconds);
}

double Throughput::peak() const {
  if (!bucket_open_) return peak_;
  return std::max(peak_, static_cast<double>(bucket_tokens_) / kPeakBucketS);
}

}  // namespace llmp::status
