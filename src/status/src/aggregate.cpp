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

}  // namespace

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

double Throughput::peak() const {
  if (!bucket_open_) return peak_;
  return std::max(peak_, static_cast<double>(bucket_tokens_) / kPeakBucketS);
}

}  // namespace llmp::status
