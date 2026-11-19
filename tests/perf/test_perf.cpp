// perf.md §6 test_perf — PerfModel semantics on a fake clock: cold gate,
// concurrency binning, half-life exactness, noise gate, prefill/cache math,
// drift report + recovery, snapshot shape, load round-trip/discount/staleness,
// idempotent redelivery.
#include <llmp/test/test.hpp>

#include <llmp/perf/perf.hpp>

#include <cmath>
#include <limits>
#include <string>

using namespace llmp;       // util::, json:: spelled short, perf.md §6 style
using namespace llmp::perf;

namespace {

const util::TimePoint t0 = util::TimePoint{};
util::TimePoint at(double seconds) {
  return t0 + std::chrono::duration_cast<util::Duration>(
                 std::chrono::duration<double>(seconds));
}

Sample decode_ks(double tps, int64_t tokens, int ka, int ke) {
  Sample s;
  s.tps = tps;
  s.tokens = tokens;
  s.k_admit = ka;
  s.k_end = ke;
  return s;
}

util::Duration days(int64_t d) { return util::Duration(d * 24 * 3600 * 1000); }

}  // namespace

TEST(cold_gate_before_min_samples) {
  PerfModel m;  // default config: min_samples 20
  for (int i = 0; i < 19; ++i) m.ingest("solo", decode_ks(40.0, 100, 1, 1), at(i));
  double v = 0.0;
  CHECK_FALSE(m.tps_at("solo", 1, v));
  m.ingest("solo", decode_ks(40.0, 100, 1, 1), at(19));
  CHECK_TRUE(m.tps_at("solo", 1, v));
  CHECK_EQ(v, 40.0);  // constant input ⇒ EWMA exactly the constant
}

TEST(bins_separate_concurrency) {
  PerfModel m;
  for (int i = 0; i < 25; ++i) m.ingest("solo", decode_ks(40.0, 100, 1, 1), at(i));
  for (int i = 0; i < 25; ++i)
    m.ingest("solo", decode_ks(20.0, 100, 2, 2), at(100 + i));
  double v = 0.0;
  CHECK_TRUE(m.tps_at("solo", 1, v));
  CHECK_EQ(v, 40.0);
  CHECK_TRUE(m.tps_at("solo", 2, v));
  CHECK_EQ(v, 20.0);
  CHECK_FALSE(m.tps_at("solo", 3, v));  // lived nowhere ⇒ cold
}

TEST(half_life_is_exact_at_one_half_life) {
  PerfModel m;  // half_life_s = 600
  for (int i = 0; i < 20; ++i) m.ingest("s", decode_ks(100.0, 100, 1, 1), at(i));
  // dt == half_life ⇒ alpha_slow == 0.5 ⇒ slow exactly halves toward the
  // (near-zero) new value. dt measured from the LAST sample at t = 19.
  m.ingest("s", decode_ks(0.0000001, 100, 1, 1), at(19 + 600.0));
  double v = 0.0;
  CHECK_TRUE(m.tps_at("s", 1, v));
  CHECK(v > 49.99 && v < 50.01);
}

TEST(short_streams_never_bin_but_still_count) {
  PerfModel::Config c;
  c.min_samples = 5;
  c.min_stream_tokens = 10;
  PerfModel m(c);
  for (int i = 0; i < 25; ++i) {
    Sample s = decode_ks(40.0, 5, 1, 1);  // 5 tokens < noise gate
    s.ttft_ms = 50.0;
    m.ingest("solo", s, at(i));
  }
  double v = 0.0;
  CHECK_FALSE(m.tps_at("solo", 1, v));  // binned zero times
  const json::Value snap = m.snapshot_json(at(100));
  const json::Value& b = snap.at("backends").at("solo");
  CHECK_EQ(b.at("requests").as_int(), int64_t{25});
  CHECK_EQ(b.at("ttft_ms").as_double(), 50.0);  // ttft still recorded
}

TEST(prefill_and_cache_ratio_math) {
  PerfModel::Config c;
  c.min_samples = 5;
  PerfModel m(c);
  for (int i = 0; i < 10; ++i) {
    Sample s = decode_ks(30.0, 100, 1, 1);
    s.prompt_n = 1000;  // tokens actually prefilled
    s.prompt_ms = 500;  // ⇒ 2000 tok/s
    s.cache_n = 1000;   // ⇒ ratio 1000/2000 = 0.5
    m.ingest("solo", s, at(i));
  }
  const json::Value snap = m.snapshot_json(at(100));  // NAMED: .at() borrows
  const json::Value& b = snap.at("backends").at("solo");
  CHECK_EQ(b.at("prefill").at("tps").as_double(), 2000.0);
  CHECK_TRUE(b.at("prefill").at("hot").as_bool(false));
  CHECK_EQ(b.at("cache_hit").at("ratio").as_double(), 0.5);
}

TEST(drift_suspect_then_recovery) {
  PerfModel::Config c;
  c.half_life_s = 100.0;
  c.fast_half_life_s = 10.0;
  c.min_samples = 5;
  PerfModel m(c);
  for (int i = 0; i < 6; ++i) m.ingest("s", decode_ks(40.0, 100, 1, 1), at(i));
  auto suspect = [&] {
    return m.snapshot_json(at(1e9)).at("backends").at("s").at("drift_suspect")
        .as_bool(true);
  };
  CHECK_FALSE(suspect());
  CHECK_FALSE(m.drift_suspect("s"));      // accessor agrees with snapshot
  CHECK_FALSE(m.drift_suspect("ghost"));  // unknown backend ⇒ false
  for (int i = 0; i < 8; ++i)  // hardware got slower: fast collapses, slow lags
    m.ingest("s", decode_ks(10.0, 100, 1, 1), at(10 + 10.0 * i));
  CHECK_TRUE(suspect());  // fast/slow diverged past drift_ratio
  CHECK_TRUE(m.drift_suspect("s"));  // accessor follows the snapshot rule
  for (int i = 0; i < 20; ++i)  // slow catches up (200 s of new truth) ⇒ clears
    m.ingest("s", decode_ks(10.0, 100, 1, 1), at(100 + 10.0 * i));
  CHECK_FALSE(suspect());
  CHECK_FALSE(m.drift_suspect("s"));
}

TEST(gen_tokens_and_prefill_readers_m6d) {
  PerfModel::Config c;
  c.min_samples = 3;
  PerfModel m(c);
  double v = 0.0;
  CHECK_FALSE(m.gen_tokens(v));        // nothing ingested yet
  CHECK_FALSE(m.prefill_tps("s", v));
  Sample s = decode_ks(40.0, 100, 1, 1);
  s.prompt_n = 50;
  s.prompt_ms = 25.0;  // prefill = 50 ÷ 0.025 s = 2000 tok/s
  m.ingest("a", s, at(0));
  m.ingest("b", s, at(1));
  CHECK_FALSE(m.gen_tokens(v));  // 2 < min_samples 3 ⇒ cold
  CHECK_FALSE(m.prefill_tps("a", v));
  m.ingest("a", s, at(2));
  m.ingest("a", s, at(3));  // "a" reaches 3 hot samples; gen is global
  CHECK_TRUE(m.gen_tokens(v));
  CHECK_EQ(v, 100.0);
  CHECK_TRUE(m.prefill_tps("a", v));
  CHECK_EQ(v, 2000.0);
  CHECK_FALSE(m.prefill_tps("b", v));   // "b" alone is still 1 sample ⇒ cold
  CHECK_FALSE(m.prefill_tps("ghost", v));  // unknown ⇒ false, never a guess
  // gen_tokens is deployment-wide: "b" saw one sample, "a" three — the
  // global count (4) gates, and the value is the pooled mean (all 100).
  const json::Value snap = m.snapshot_json(at(3));
  const json::Value& g = snap.at("gen_tokens");
  CHECK_EQ(g.at("samples").as_int(0), int64_t{4});
  CHECK_EQ(g.at("tokens").as_double(0.0), 100.0);
  CHECK_TRUE(g.at("hot").as_bool(false));
  CHECK_TRUE(g.at("age_s").is_number());
  {  // state-file round-trip (StateStore forwards this root key verbatim)
    const json::Value fresh = m.snapshot_json(at(3));  // age 0 ⇒ no truncation
    PerfModel m2(c);
    CHECK_TRUE(m2.load_json(fresh, at(3), days(1)));
    CHECK_TRUE(m2.gen_tokens(v));
    CHECK_EQ(v, 100.0);
  }
  {  // staleness applies to the global stat too (own age_s)
    PerfModel m3(c);
    m3.load_json(m.snapshot_json(at(1e6)), at(1e6), days(1));
    CHECK_FALSE(m3.gen_tokens(v));  // ancient ⇒ dropped
  }
}

TEST(k_attribution_rounds_mean_of_admit_and_end) {
  PerfModel m;
  for (int i = 0; i < 25; ++i)
    m.ingest("s", decode_ks(33.0, 100, 2, 3), at(i));  // round((2+3)/2) = 3
  double v = 0.0;
  CHECK_TRUE(m.tps_at("s", 3, v));
  CHECK_EQ(v, 33.0);
  CHECK_FALSE(m.tps_at("s", 2, v));
  CHECK_FALSE(m.tps_at("s", 4, v));
}

TEST(snapshot_shape_sorted_rounded_config) {
  PerfModel m;
  for (int i = 0; i < 25; ++i) {
    m.ingest("b-second", decode_ks(37.256, 100, 1, 1), at(i));
    m.ingest("a-first", decode_ks(20.0, 100, 1, 1), at(i));
  }
  const json::Value snap = m.snapshot_json(at(1000));
  CHECK_TRUE(snap.at("config").is_object());
  const json::Value& bs = snap.at("backends");
  CHECK_EQ(bs.items().size(), size_t{2});
  CHECK_EQ(bs.items()[0].first, std::string("a-first"));  // sorted
  CHECK_EQ(bs.items()[1].first, std::string("b-second"));
  const auto& bins = bs.at("b-second").at("tps_by_k").elems();
  CHECK_EQ(bins.size(), size_t{1});
  CHECK_EQ(bins[0].at("tps").as_double(), 37.26);  // round2 doctrine
  CHECK_EQ(bins[0].at("k").as_int(), int64_t{1});
  CHECK_TRUE(bins[0].at("hot").as_bool(false));
  CHECK_EQ(bs.at("b-second").at("age_s").as_double(), 976.0);  // 1000 − last(24)
  const json::Value& g = snap.at("gen_tokens");  // root key since M6d
  CHECK_EQ(g.at("samples").as_int(0), int64_t{50});
  CHECK_EQ(g.at("tokens").as_double(0.0), 100.0);
  CHECK_EQ(g.at("age_s").as_double(-1.0), 976.0);  // same clock as the entries
}

TEST(load_roundtrip_discount_and_staleness) {
  PerfModel::Config c;  // half_life 600
  PerfModel src(c);
  for (int i = 0; i < 25; ++i) src.ingest("s", decode_ks(42.0, 100, 1, 1), at(i));

  {  // fresh load (age 0): values seed, samples survive, hot holds
    const json::Value snap = src.snapshot_json(at(24));  // last update t=24
    PerfModel m(c);
    CHECK_TRUE(m.load_json(snap, at(24), days(30)));
    double v = 0.0;
    CHECK_TRUE(m.tps_at("s", 1, v));
    CHECK_EQ(v, 42.0);
  }
  {  // snapshot taken exactly one half-life old: weight halves 25 → 12 ⇒ cold
    const json::Value snap = src.snapshot_json(at(624));  // last update t=24
    PerfModel m(c);
    CHECK_TRUE(m.load_json(snap, at(624), days(30)));
    double v = 0.0;
    CHECK_FALSE(m.tps_at("s", 1, v));  // 12 < 20 ⇒ cold fallback (decision #30)
    const json::Value out = m.snapshot_json(at(624));
    CHECK_EQ(out.at("backends").at("s").at("tps_by_k").elems()[0].at("samples").as_int(),
             int64_t{12});
    CHECK_EQ(out.at("backends").at("s").at("tps_by_k").elems()[0].at("tps").as_double(),
             42.0);  // the VALUE survives; only confidence decays
  }
  {  // older than max_age ⇒ ignored ⇒ nothing loaded
    const json::Value snap = src.snapshot_json(at(624));
    PerfModel m(c);
    CHECK_FALSE(m.load_json(snap, at(624), util::Duration(300 * 1000)));
  }
  {  // malformed shapes never crash, always false
    PerfModel m(c);
    CHECK_FALSE(m.load_json(json::Value{}, at(0), days(30)));
  }
}

TEST(redelivery_same_instant_is_idempotent) {
  PerfModel m;
  const Sample s = decode_ks(40.0, 100, 1, 1);
  for (int i = 0; i < 19; ++i) m.ingest("s", s, at(5));  // same instant ×19
  double v = 0.0;
  CHECK_FALSE(m.tps_at("s", 1, v));  // cold: 19 < 20
  m.ingest("s", s, at(6));           // dt > 0 resumes normal folding
  CHECK_TRUE(m.tps_at("s", 1, v));   // 20 samples now
  CHECK_EQ(v, 40.0);                 // α=0 kept the constant intact
}

// Hardening pass: an adversarial/broken upstream cannot poison an EWMA with
// ±inf/NaN (the blend makes inf permanent: inf + α(finite − inf) = NaN, and
// NaN is sticky under every alpha — the hot gate would stay lit forever).
// The parser already rejects out-of-range literals (parse.cpp: isinf ⇒ fail)
// and dump writes null — what remains are ARITHMETIC paths inside the model.
TEST(nonfinite_samples_cannot_poison) {
  PerfModel::Config c;
  c.min_samples = 3;
  PerfModel m(c);
  double v = 0.0;
  // tps = +inf passes the ingest `> 0` gate and dies at the update boundary;
  // tps = NaN never passes `> 0`. Neither may COUNT toward the hot gate.
  m.ingest("s", decode_ks(HUGE_VAL, 100, 1, 1), at(0));
  m.ingest("s", decode_ks(std::nan(""), 100, 1, 1), at(1));
  CHECK_FALSE(m.tps_at("s", 1, v));  // 0 accepted samples — not 2
  for (int i = 0; i < 3; ++i) m.ingest("s", decode_ks(50.0, 100, 1, 1), at(2 + i));
  CHECK_TRUE(m.tps_at("s", 1, v));
  CHECK_EQ(v, 50.0);  // the truth survives; no NaN shadow
  // prompt_ms = 1e-323 ⇒ ms/1000 UNDERFLOWS to exactly 0.0 (both inputs are
  // parse-legal finite doubles): the divide must not happen at all (UBSan
  // float-divide-by-zero), and the bin must stay cold.
  Sample bad = decode_ks(50.0, 0, 1, 1);  // tokens 0: keeps gen-stats clean
  bad.prompt_n = int64_t{4000000000000000000};
  bad.prompt_ms = 1e-323;
  for (int i = 0; i < 4; ++i) m.ingest("p", bad, at(10 + i));
  CHECK_FALSE(m.prefill_tps("p", v));
  // prompt_ms = 1e-320 ⇒ /1000 gives a subnormal ≠ 0; the quotient overflows
  // to +inf — the update gate is the backstop, prefill stays cold.
  bad.prompt_ms = 1e-320;
  for (int i = 0; i < 4; ++i) m.ingest("q", bad, at(20 + i));
  CHECK_FALSE(m.prefill_tps("q", v));
  // load_json seed path: the PARSER cannot produce inf, but json::Value can
  // be CONSTRUCTED with it (hand-built doc / future parser change) — the
  // seed refuses non-finite values and adopts nothing.
  json::Value doc = json::Value::object();
  json::Value backends = json::Value::object();
  json::Value be = json::Value::object();
  be["age_s"] = json::Value(0.0);
  json::Value pre = json::Value::object();
  pre["tps"] = json::Value(std::numeric_limits<double>::infinity());
  pre["samples"] = json::Value(int64_t{10});
  be["prefill"] = std::move(pre);
  backends["evil"] = std::move(be);
  doc["backends"] = std::move(backends);
  PerfModel m2(c);
  CHECK_FALSE(m2.load_json(doc, at(0), days(1)));  // zero stats adopted
  CHECK_FALSE(m2.prefill_tps("evil", v));
}

TEST_MAIN()
