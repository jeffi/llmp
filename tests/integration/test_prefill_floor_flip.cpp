// tests/integration — test_prefill_floor_flip (workplan-41 §6, decision #41):
// the placement flip itself, on the real binaries — the last wire (the app
// adapter forwarding PerfModel::prefill_floor) proven by what placement DOES,
// twice, on boots that differ in exactly one mock flag.
//
// The claim #41 made in doubles at the unit tier (test_measured_policy) is
// that a warm box keeps its conversation unless a rival beats it by more than
// one floor. The corollary this suite pins e2e: a box whose fit carries a
// 330 ms floor LOSES re-prefilling traffic to an identical box whose fit does
// not, even when speed, load and hints match exactly. The floored box is
// booted `--prefill-floor 330` — reporting only, pinned by
// test_prefill_floor_flag: stream, wall clock and prompt_n untouched — so the
// only thing its model can learn that the twin's steady state cannot is an
// intercept of 330 rather than ~0, and the only thing the score can charge
// differently is the floor.
//
// Two legs, one fleet spec, `--tune-min-samples 3` so the ladder the ctor
// derives (fit gate 2×3 = 6 prompt samples, floor gate 4×3 = 12) crosses
// inside the budget instead of waiting on 80 turns per box:
//
//   FLOORED leg — box `aaa` carries --prefill-floor 330; `zzz` carries
//   --prefill-floor 2 --prefill-floor-after 1=0 — a 2 ms floor on its FIRST
//   reported generation (the O_z park below) and 0 steady state. The
//   attribution is unchanged — the witness reads zzz's floor at a fraction
//   of a ms against aaa's 330, bound below at 1 — and the flag exists for
//   the intercept's SIGN, which the bare boot left to a coin. IN NUMBERS:
//   boot zzz with no floor and every fed sample answers y = 10·x exactly,
//   the LS intercept is mathematically 0, and the decayed sums land at
//   0 ± ~1e-13 ms; one negative ulp trips perf's deny (derive_fit_locked's
//   intercept ≥ 0, decision #41 — a negative floor would subsidise moving),
//   fitted renders false, zzz is unpriced, and the REQUIRE at the witness
//   correctly fires. That is the product being right; the release-gate
//   machine landed that coin's tails twice running. Sign by construction
//   kills the coin instead: a first generation carrying +2 ms over n ≈ 15
//   samples puts the intercept at the mean-floor term ē = 2/n ≈ +0.13 ms
//   plus the LS-leverage term (x̄ − x_first)·2/Sxx ≈ +0.25 ms ⇒ measured
//   +0.38 ms — twelve orders above the ulp noise, so fitted=true is not a
//   draw any more, it is the only side the arithmetic can land on. The
//   steady 0 keeps the floor the probes price at ≈ 0: 330 vs ~0 stands;
//   speeds equal (and the decode rate is the BACKEND-REPORTED
//   predicted_per_second, exactly 100.0 in both models, so every surviving
//   score term matches by construction, not by tolerance). Traffic is steered
//   by PARKING a box: both mocks boot --hold --slots 1 and llmp boots
//   slots=1, so a held request makes its box slot-full and §7.1's candidate
//   filter skips it — an exclusion wall with no deadline (test_tune_measured
//   doctrine). Choreography: W1 (fresh session → tie-breaks onto aaa by
//   name, binding it there), O_z (fresh session → LRU sends it to zzz — the
//   phase-1 wall), 14 varying-length prompts (aaa alone ⇒ all to aaa; its
//   fit crosses the fit gate behind the wall), release zzz, then W1b — the
//   SAME prompt as W1, hence the same digest-derived session, hence the same
//   aaa binding — and here is the point: on the floored leg the score at
//   that instant PREFERS zzz (aaa's fit is hot and re-prefill is priced),
//   yet a bound session with a healthy free bound box is a KEEP: affinity
//   outranks scoring (§7.2), so W1b parks on aaa anyway. 14 more prompts →
//   zzz alone; release aaa. Then /stats shows aaa's fit fitted with
//   floor_ms ≈ 330 and n ≥ the floor gate, and four fresh-session 512-char
//   probes — unique first chars, so neither box holds their prefix and both
//   honestly re-prefill the whole thing — must ALL land on zzz, each start
//   record a priced CONTEST whose runner-up is the floored box with a ratio
//   strictly above 1.
//
//   FLAG-OFF leg — same fleet, same choreography, no floor anywhere, and
//   the harvest traffic re-asks ONE prompt per box instead of varying fresh
//   ones. That is a deliberate choice with teeth: the mock's slot LCP serves
//   the whole re-asked prompt, prompt_n reports 0, and the prompt_n > 0
//   ingest guard feeds the fit NOTHING — so the fit is refused on evidence
//   count, prefill_tps answers false, and t_pre is never charged on either
//   box. With every
//   surviving term bit-identical across the two boxes (decode rate is the
//   BACKEND-REPORTED predicted_per_second, exactly 100.0 in both models;
//   tokens_est is one deployment-wide EWMA; queue and active match by
//   choreography), the
//   probes are not near-ties, they are EXACT ties. That is what makes a tie
//   impossible to mistake for a win and vice versa: the boxes are named
//   `aaa`/`zzz` so the §7.1 tie-break chain (fewer active → least recently
//   used → name) sends the first probe to aaa — the floored box — and strict
//   LRU then alternates aaa,zzz,aaa,zzz. Every probe the floored fleet sends
//   to zzz therefore CONTRADICTS the tie direction the same LRU state
//   produced on the flag-off fleet; the contradiction is the floor, and
//   nothing else can produce it. The flag-off start records say ratio == 1.0
//   EXACTLY: the priced gap is zero when there is no floor to price.
//
// Why the flag-off leg cannot run the varying prompts either: a no-floor
// box fed varying prompts fits to intercept ≈ 0 ± ulps — a TRUE “no floor
// here” answer (perf's doctrine: a box with no measurable floor is truth,
// not a defect) — and the fitted rates of the two boxes then differ by ulps
// of LS arithmetic over sums decayed on different sample clocks. A probe
// would follow whichever fit happened to land high, which is neither the tie
// rules nor the floor; the first draft of this suite proved that at the cost
// of a flaky leg. Refusing the fit outright leaves the comparison EXACT,
// the only ground on which "no systematic preference beyond the documented
// tie rules" can be asserted rather than wished for. It is also the honest
// picture of a fleet with no floor evidence: the floor gate (4×) sits above
// the fit gate (2×), so any fleet that has not crossed the harder gate is
// exactly in this state — charged no floor, and (MeasuredPolicy's override,
// pinned at unit tier) no §7.1 penalty drop either.
//
// Budgets are latency()-scaled per 00-infra §4; the suite is RUN_SERIAL (see
// CMakeLists.txt) like every fleet whose measurement accrues over seconds of
// choreography. Ports are kernel-assigned (--port 0); nothing here goes near
// the live proxy.
#include <cmath>
#include <chrono>
#include <memory>
#include <string>
#include <vector>

#include <llmp/json/json.hpp>

#include "proc_env.hpp"

namespace {

using itest::LmpProc;
using itest::MockProc;
using itest::RawConn;
using llmp::json::Value;
using llmp::test::latency;
using llmp::test::wait_until;

std::string num(long long v) { return std::to_string(v); }

// Tolerance CHECK with the kit's report line (the kit ships only exact
// CHECK_EQ; these are computed doubles that travel through JSON).
inline void check_near(double got, double want, double eps, const char* what,
                       const char* file, int line) {
  if (!(std::fabs(got - want) < eps))
    ::llmp::test::report(file, line,
                         std::string("CHECK_NEAR(") + what + ") -> " +
                             std::to_string(got) + " vs " + std::to_string(want));
}
#define CHECK_NEAR(got, want, eps, what) \
  check_near((got), (want), (eps), (what), __FILE__, __LINE__)

Value stats(uint16_t port) {
  RawConn c;
  REQUIRE_MSG(c.connect(port), "stats connect failed");
  REQUIRE(c.get("/stats"));
  REQUIRE(c.await_complete(latency(10000)));
  const auto parsed = llmp::json::parse(c.body());
  const auto* v = std::get_if<Value>(&parsed);
  REQUIRE_MSG(v != nullptr && v->is_object(), "stats is not JSON");
  return *v;
}

// perf.backends.<be>.prefill (Null when absent). The block the SCORE reads
// through the adapter — the witness the flip is claimed against.
Value prefill_of(uint16_t port, const std::string& be) {
  const Value st = stats(port);  // NAMED local: views must not read a temp
  if (!st.has("perf")) return Value();
  const Value& bs = st.at("perf").at("backends");
  if (!bs.has(be)) return Value();
  return bs.at(be).at("prefill");
}

int active_of(uint16_t port, const std::string& be) {
  const Value st = stats(port);
  for (const Value& b : st.at("backends").elems())
    if (b.at("name").as_string() == be)
      return static_cast<int>(b.at("active").as_int(-1));
  return -1;
}

int total_active(uint16_t port) {
  const Value st = stats(port);
  int n = 0;
  for (const Value& b : st.at("backends").elems())
    n += static_cast<int>(b.at("active").as_int(0));
  return n;
}

// ---- mock control plane (both mocks boot --hold --control-port 0) ----------

uint16_t ctrl_or_die(const MockProc& m) {
  const uint16_t p = m.control_port();
  REQUIRE_MSG(p != 0, "mock control port never came up");
  return p;
}

// The mock's park queue (requests waiting on a release; released ones are
// already out of it — test_tune_measured's held_at reading).
int held_at(uint16_t ctrl) {
  RawConn r;
  if (!r.connect(ctrl)) return -1;
  if (!r.get("/control/state")) return -1;
  if (!r.await_complete(latency(2000))) return -1;
  const auto parsed = llmp::json::parse(r.body());
  const auto* v = std::get_if<Value>(&parsed);
  if (!v || !v->is_object()) return -1;
  return static_cast<int>(v->at("held_requests").as_int(-1));
}

void release_all(uint16_t ctrl) {
  RawConn r;
  if (!r.connect(ctrl)) return;  // a missed release re-fires next slice
  static_cast<void>(r.get("/control/release?n=all"));
  static_cast<void>(r.await_complete(latency(5000)));
}

// ---- the fleet --------------------------------------------------------------

// aaa = the candidate floored box. The name is load-bearing, not cosmetic:
// on a FULL tie the §7.1 chain ends at the smaller name, so aaa wins every
// tie the score cannot break — which is exactly why a zzz win can only be
// arithmetic. zzz = the twin whose floor lasts exactly ONE reported
// generation (2 ms on O_z, then 0 — floored leg only; the flag-off boot is
// bare). The header and the witness below carry the sign argument; brief:
// the +2 ms first generation makes zzz's fitted intercept positive by
// construction, so `fitted` cannot fall on the ulp side of the ≥ 0 gate.
struct Fleet {
  explicit Fleet(bool floored)
      : aaa(make_mock(floored ? std::vector<std::string>{"--prefill-floor", "330"}
                              : std::vector<std::string>{})),
        zzz(make_mock(floored ? std::vector<std::string>{"--prefill-floor", "2",
                                                         "--prefill-floor-after", "1=0"}
                              : std::vector<std::string>{})) {
    REQUIRE_MSG(aaa.started() && zzz.started(), "mockllama spawn failed");
    ctrl_a = ctrl_or_die(aaa);
    ctrl_z = ctrl_or_die(zzz);
    const std::vector<std::string> args{
        "--port", "0",
        "--tune", "measured",
        "--tune-min-samples", "3",  // ctor ladder: fit gate 6, floor gate 12
        "--probe-interval", "inf",  // no synthetic samples touch the tie
        "--migrate-margin", "1",    // the seam is not this test's subject
        "--log-json",
        "--backend",
        "aaa=http://127.0.0.1:" + num(aaa.port()) + ",slots=1,speed=100",
        "--backend",
        "zzz=http://127.0.0.1:" + num(zzz.port()) + ",slots=1,speed=100"};
    l = std::make_unique<LmpProc>(args);
    REQUIRE_MSG(l->started() && l->port() != 0,
                "llmp spawn failed:\n" + l->log_contents());
    REQUIRE_MSG(itest::wait_backends_healthy(l->port(), latency(15000)),
                "backends never healthy:\n" + l->log_contents());
  }
  static MockProc make_mock(const std::vector<std::string>& extra) {
    std::vector<std::string> a{"--port", "0", "--slots", "1", "--speed", "100",
                               "--tokens", "24", "--hold", "--control-port", "0"};
    for (const auto& e : extra) a.push_back(e);
    return MockProc{std::move(a)};
  }
  ~Fleet() {
    if (l) l->terminate();
    aaa.terminate();
    zzz.terminate();
  }
  MockProc aaa;
  MockProc zzz;
  uint16_t ctrl_a = 0, ctrl_z = 0;
  std::unique_ptr<LmpProc> l;
};

// A prompt of exactly `len` chars with a caller-chosen FIRST char. Identity
// is digest-derived and both affinity and the mock's LCP are prefix-based,
// so a unique first char makes the request a fresh session that neither box
// can hit and the mock must fully re-prefill — while equal `len` keeps
// prompt_n (the fit's x) bit-identical across prompts.
std::string prompt_n(char first, size_t len) {
  std::string s(len, '.');
  s[0] = first;
  return s;
}

// One chat through the proxy. During a phase the parked box never receives
// the request (slot-full ⇒ §7.1 filter) and the target box holds it until
// its OWN control port is released — release-oldest drains exactly the
// target's arrivals, because the occupant sits on the OTHER mock's queue and
// that port goes untouched until unpark. During probes no park exists, so
// both ports drain and a stray placement to either box cannot hang the leg.
// Releases fire every slice; no deadline can race them.
uint16_t g_release_port = 0;  // phase wall: 0 = release both (no park live)

std::string chat_one(Fleet& f, const std::string& prompt, bool park_phase) {
  const uint16_t p = f.l->port();
  REQUIRE_MSG(park_phase ? g_release_port != 0 : g_release_port == 0,
              "release scope does not match the phase");
  RawConn c;
  REQUIRE_MSG(c.connect(p), "client connect failed");
  const int base = total_active(p);
  REQUIRE(c.post("/v1/chat/completions", mtest::chat_body(prompt, false)));
  const auto deadline = std::chrono::steady_clock::now() + latency(30000);
  for (;;) {
    if (c.await_complete(std::chrono::milliseconds(100))) break;
    if (park_phase) {
      release_all(g_release_port);  // the target's port only — the wall stays
    } else {
      release_all(f.ctrl_a);
      release_all(f.ctrl_z);
    }
    if (std::chrono::steady_clock::now() > deadline)
      REQUIRE_MSG(false, "chat never completed: " + prompt);
  }
  REQUIRE_MSG(c.status() == 200, "chat not 200");
  const std::string backend = c.header("X-LLMP-Backend");
  REQUIRE_MSG(backend == "aaa" || backend == "zzz",
              "chat without backend witness: " + backend);
  REQUIRE_MSG(wait_until([&] { return total_active(p) <= base; }, latency(10000)),
              "gauge never returned to pre-chat value");
  return backend;
}

// Which control port the CURRENT phase may drain (the parked mock's queue
// holds the wall and must stay held until unpark).
// NOTE: declared above chat_one; run_fleet owns its lifecycle.

// Park a request and prove the Router admitted it — the WALL of the phase,
// no deadline, no re-arm. Phase 2 re-sends W1's exact prompt so the request
// arrives as a BOUND session keep (§7.2: affinity outranks scoring, which is
// what parks the floored box even after its own hot fit makes the score
// prefer the rival — the park must survive the very arithmetic this test is
// about to prove).
void park(Fleet& f, const std::string& box, std::unique_ptr<RawConn>& w,
          const std::string& prompt) {
  const uint16_t p = f.l->port();
  w = std::make_unique<RawConn>();
  REQUIRE_MSG(w->connect(p), "park connect failed");
  REQUIRE(w->post("/v1/chat/completions", mtest::chat_body(prompt, false)));
  const uint16_t ctrl = box == "aaa" ? f.ctrl_a : f.ctrl_z;
  REQUIRE_MSG(wait_until([&] { return held_at(ctrl) == 1; }, latency(8000)),
              "park never reached the mock's hold queue on " + box);
  REQUIRE_MSG(wait_until([&] { return active_of(p, box) == 1; }, latency(8000)),
              "park never went active on " + box);
}

// Release the park, drain its own completion, wait for the gauge.
void unpark(Fleet& f, const std::string& box, std::unique_ptr<RawConn>& w) {
  const uint16_t p = f.l->port();
  release_all(box == "aaa" ? f.ctrl_a : f.ctrl_z);
  REQUIRE_MSG(w->await_complete(latency(30000)), "park never completed on " + box);
  w.reset();
  REQUIRE_MSG(wait_until([&] { return total_active(p) == 0; }, latency(10000)),
              "gauge never cleared after the " + box + " release");
}

// `start` records with a tune stamp, in log order.
struct StartRec {
  std::string backend;
  std::string runner;
  double ratio = 0.0;
  bool keep = false;
  bool has_tune = false;
};
std::vector<StartRec> stamped_starts(const std::string& log) {
  std::vector<StartRec> out;
  size_t pos = 0;
  while (pos < log.size()) {
    const size_t nl = log.find('\n', pos);
    const std::string line =
        log.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
    pos = nl == std::string::npos ? log.size() : nl + 1;
    if (line.find("\"ev\":\"start\"") == std::string::npos) continue;
    const auto parsed = llmp::json::parse(line);
    const auto* v = std::get_if<Value>(&parsed);
    if (!v || !v->is_object()) continue;
    StartRec r;
    r.backend = v->at("backend").as_string();
    if (v->has("tune")) {
      const Value& t = v->at("tune");
      r.has_tune = true;
      r.runner = t.at("runner").as_string();
      r.ratio = t.at("ratio").as_double(0.0);
      r.keep = t.at("keep").as_bool(false);
    }
    out.push_back(std::move(r));
  }
  return out;
}

constexpr int kHarvest = 14;  // per box: above the 12-sample floor gate, margin for decay
constexpr size_t kFlatLen = 512;  // the flag-off leg's prompt size — and the probes'

const std::vector<int>& varying_lens() {
  static const std::vector<int> lens = [] {
    std::vector<int> lens_ = [] {
      std::vector<int> v;
      for (int i = 0; i < kHarvest; ++i) v.push_back(120 + i * 75);
      return v;
    }();
    return lens_;
  }();
  return lens;
}

// Distinct first chars for every prompt in the suite: harvest turns, 4 probes,
// O_z, W1. A shared first char could share a checkpoint and merge sessions;
// none here does.
constexpr const char* kChars1 = "abcdefghijklmn";  // phase-1 harvest (14)
constexpr const char* kChars2 = "opqrstuvwxyzABCD";  // phase-2 harvest (14+)
constexpr const char* kProbeChars = "1234";
constexpr char kCharW1 = 'W';  // the binding turn (and its keep re-ask W1b)
constexpr char kCharOz = 'O';  // the phase-1 park on zzz

// Drive both phases, assert the /stats witnesses, run the four probes, and
// hand the caller their X-LLMP-Backend sequence.
std::vector<std::string> run_fleet(Fleet& f, bool floored) {
  const uint16_t p = f.l->port();

  // Harvest traffic differs by leg, and the difference is the whole design.
  //
  //   FLOORED: fresh sessions of VARYING length — the fit needs prompt-n
  //   variance to fit at all, and 14 turns per box clear the 4× floor gate.
  //
  //   FLAG-OFF: ONE prompt re-asked per box. The mock's slot LCP serves the
  //   whole prompt from the second turn on, so the re-asks report
  //   prompt_n = 0 and feed the fit NOTHING (the prompt_n > 0 ingest guard
  //   that gates the ratio also gates the fit), while their completions
  //   keep the k=1 decode bins hot at the reported 100.0. The fit stays
  //   denied on evidence COUNT (n below the 2× gate), prefill_tps answers
  //   false, t_pre is never charged, and the probes' scores are
  //   BIT-identical across the boxes — exact ties decided by the
  //   documented chain, not by ulps of two fits that learned the same
  //   y = 10·x line on different sample clocks. (A varying flag-off
  //   harvest WOULD fit both boxes to intercept ≈ 0 ± ulps — a true “no
  //   floor here” answer, as the first draft of this suite discovered at
  //   the cost of a flaky leg: probes then chase whichever fitted rate
  //   landed a ulp high, and no placement test may own that coin flip. An
  //   honest fleet with no floor evidence is exactly the denied-for-thin
  //   state this leg drives instead.)
  const std::string ha_prompt = prompt_n('A', kFlatLen);  // flag-off: aaa's re-ask
  const std::string hz_prompt = prompt_n('B', kFlatLen);  // flag-off: zzz's re-ask

  // W1: a fresh session on a cold fleet ties exactly (no bins, no prefill,
  // hints equal) and the chain's LAST link — the name — lands it on aaa,
  // binding it there. This turn is load-bearing twice: it is aaa's first
  // prompt sample AND the reason O_z below sees aaa as recently-used.
  const std::string w1 = prompt_n(kCharW1, floored ? 200 : kFlatLen);
  CHECK_EQ(chat_one(f, w1, /*park_phase =*/false), std::string("aaa"));

  // Phase 1: O_z parks on zzz — fresh session, and aaa is now the
  // recently-used box, so the same exact tie sends O_z to zzz by LRU. With
  // zzz slot-full, §7.1's filter hands every following turn to aaa: the fit
  // crosses its gates behind an exclusion wall, not on arithmetic.
  std::unique_ptr<RawConn> parkz;
  park(f, "zzz", parkz, prompt_n(kCharOz, floored ? 300 : kFlatLen));
  g_release_port = f.ctrl_a;  // the wall is zzz's; only aaa's queue may drain
  for (size_t i = 0; i < static_cast<size_t>(kHarvest); ++i) {
    const std::string prompt =
        floored ? prompt_n(kChars1[i], static_cast<size_t>(varying_lens()[i]))
                : ha_prompt;
    CHECK_EQ(chat_one(f, prompt, /*park_phase =*/true), std::string("aaa"));
  }
  unpark(f, "zzz", parkz);
  g_release_port = 0;

  // Phase 2: aaa parks via W1b — the EXACT W1 prompt again, hence the same
  // digest, hence the same session and binding. A kept binding with a
  // healthy free bound box is admitted there WITHOUT contest, which matters
  // on the floored leg precisely because by now the score would prefer zzz:
  // aaa's fit is hot and charges what zzz's does not. The wall is affinity.
  std::unique_ptr<RawConn> parka;
  park(f, "aaa", parka, w1);
  g_release_port = f.ctrl_z;  // the wall is aaa's now
  for (size_t i = 0; i < static_cast<size_t>(kHarvest); ++i) {
    const std::string prompt =
        floored ? prompt_n(kChars2[i], static_cast<size_t>(varying_lens()[i]))
                : hz_prompt;
    CHECK_EQ(chat_one(f, prompt, /*park_phase =*/true), std::string("zzz"));
  }
  unpark(f, "aaa", parka);
  g_release_port = 0;

  // The estimator witnesses, read BEFORE any probe touches a fit.
  const Value fa = prefill_of(p, "aaa");
  REQUIRE_MSG(!fa.is_null(), "aaa grew no prefill block");
  const Value fz = prefill_of(p, "zzz");
  REQUIRE_MSG(!fz.is_null(), "zzz grew no prefill block");
  if (floored) {
    // The whole point, visible in the snapshot the score reads: aaa's fit is
    // fitted, its intercept is the mock's 330 ms floor, and n crossed the
    // 4× gate. zzz received the SAME prompt shapes with its floor switched
    // off after its first generation: its fit is fitted too (so its
    // re-prefill IS priced — the probes do not land on zzz because zzz
    // escaped pricing) and its derived floor is a fraction of a ms against
    // aaa's 330. The probes' zzz wins are the differential, not a free pass.
    REQUIRE_MSG(fa.at("fitted").as_bool(false),
                "aaa's fit never engaged:\n" + llmp::json::dump(fa));
    CHECK_NEAR(fa.at("floor_ms").as_double(-1.0), 330.0, 1.0,
               "aaa's fitted floor is the mock's --prefill-floor");
    REQUIRE_MSG(fa.at("n").as_double(0.0) >= 12.0,  // 4 × --tune-min-samples
                "aaa never crossed the floor gate: " +
                    num(static_cast<long long>(fa.at("n").as_double(0.0) * 100)));
    // WHY THIS REQUIRE CANNOT OWN A COIN FLIP (sign by construction, in
    // numbers). Booted bare, every sample zzz feeds satisfies y = 10·x
    // exactly, so its LS intercept is mathematically 0 and the decayed-sum
    // arithmetic lands at 0 ± ~1e-13 ms. A negative ulp trips
    // derive_fit_locked's deny (intercept ≥ 0 — decision #41's correct
    // doctrine: a negative floor would subsidise moving), fitted renders
    // false, zzz comes unpriced, and this REQUIRE fires on a test bug, not
    // a product one: the release-gate machine landed that tails twice
    // running. So zzz boots --prefill-floor 2 --prefill-floor-after 1=0 —
    // the +2 ms rides O_z alone — and the intercept becomes ē +
    // (x̄−x_Oz)·2/Sxx ≈ +0.13 ms + +0.25 ms = the MEASURED +0.38 ms,
    // twelve ORDERS above the ulp noise: the deny side is arithmetically
    // unreachable and fitted=true is inevitable, not drawn. The bound below
    // holds the attribution anyway: the measured 0.38 ms floor vs aaa's 330
    // leaves the probes' differential entirely the 330.
    REQUIRE_MSG(fz.at("fitted").as_bool(false),
                "zzz's fit never engaged — the contrast leg is unpriced:\n" +
                    llmp::json::dump(fz));
    CHECK(fz.at("floor_ms").as_double(0.0) < 1.0);
  } else {
    // No floor evidence anywhere: re-asked prompts report prompt_n = 0 and
    // never enter the fit, so n stays a handful and the fit is refused on
    // evidence COUNT — prefill_tps answers false and t_pre is never charged
    // on either box. This is the measured tier with no floor evidence: the
    // state in which MeasuredPolicy retains the §7.1 penalty (a half-known
    // trade prices nothing; the unit pins are test_measured_policy's) and
    // the state every real fleet is in until its fit crosses the 4× gate.
    CHECK_EQ(fa.at("fitted").as_bool(true), false);
    CHECK_EQ(fz.at("fitted").as_bool(true), false);
    CHECK_NEAR(fa.at("floor_ms").as_double(-1.0), 0.0, 1e-9,
               "an unfitted fit renders no floor (aaa)");
    CHECK_NEAR(fz.at("floor_ms").as_double(-1.0), 0.0, 1e-9,
               "an unfitted fit renders no floor (zzz)");
  }

  // The probes: fresh sessions (chars 1..4 share no checkpoint with anything
  // above), 512 chars for either box to re-prefill, and identical LRU state
  // across the legs — aaa's last admit is W1b, zzz served the last harvest
  // turn — so the tie direction at probe time is aaa on BOTH legs (LRU, and
  // again by name if LRU ever tied).
  std::vector<std::string> probes;
  for (size_t i = 0; i < 4; ++i)
    probes.push_back(chat_one(f, prompt_n(kProbeChars[i], kFlatLen), false));
  return probes;
}

}  // namespace

TEST(floored_box_loses_reprefill_traffic_to_the_unfloored_box) {
  Fleet f{/*floored = */ true};
  const std::vector<std::string> probes = run_fleet(f, true);
  // THE FLIP, four for four: every re-prefilling probe leaves the floored
  // box — against an LRU state AND a name order that both favour it. If the
  // floor were not charged, the tie-break chain would have answered aaa,
  // exactly where the flag-off leg's probe 1 lands below.
  for (size_t i = 0; i < 4; ++i)
    CHECK_EQ_MSG(probes[i], std::string("zzz"),
                 "probe " + num(static_cast<long long>(i)) +
                     " stayed on the floored box — the floor "
                     "was not charged — THE FEATURE");

  // The audit leg of the witness. The four probes are the LAST four start
  // records (temporally, and nothing follows them); each must be a priced
  // CONTEST — not a keep — whose runner-up is the floored box and whose
  // ratio (winner ÷ runner-up) is strictly above 1: the priced gap IS the
  // 0.33 s that t_pre charged.
  std::vector<StartRec> starts = stamped_starts(f.l->log_contents());
  REQUIRE_MSG(starts.size() >= 4, "start records missing");
  const size_t n0 = starts.size() - 4;
  for (size_t i = 0; i < 4; ++i) {
    const StartRec& s = starts[n0 + i];
    CHECK(s.has_tune);
    CHECK(!s.keep);
    CHECK_EQ(s.backend, probes[i]);
    CHECK_EQ(s.runner, std::string("aaa"));
    CHECK(s.ratio > 1.01);
  }
}

TEST(no_floor_means_no_preference_beyond_the_documented_tie_rules) {
  Fleet f{/*floored = */ false};
  const std::vector<std::string> probes = run_fleet(f, false);
  // The exact alternating tie sequence [aaa, zzz, aaa, zzz]: probe 1 lands
  // on aaa — the floored box's seat, won by LRU and name, which the floored
  // fleet above can NEVER win — and strict LRU alternation carries the rest
  // (each admit restamps last_used, so the chain's third link never fires
  // twice). Every score is bit-identical across the boxes — no t_pre with
  // the fit refused, decode rate the reported 100.0 in both, tokens_est
  // deployment-wide, queue and active matched by choreography — so these are
  // EXACT ties, not ulp coin-flips: any systematic preference for zzz here
  // would mean #41 charged something it must not charge.
  const std::vector<std::string> want = {"aaa", "zzz", "aaa", "zzz"};
  for (size_t i = 0; i < 4; ++i)
    CHECK_EQ_MSG(probes[i], want[i], "probe " + num(static_cast<long long>(i)) + " broke the tie sequence");

  // The priced fingerprint of a tie: ratio == 1.0 EXACTLY (best ÷ an
  // equal-valued runner-up is IEEE-exact), the rival honestly named, and no
  // keep anywhere. This is the numerical half of "no systematic preference
  // beyond the documented tie rules": the SAME records the floored leg
  // charges ratio > 1.01 to come back gap-free when the flag is off.
  const std::vector<StartRec> starts = stamped_starts(f.l->log_contents());
  REQUIRE_MSG(starts.size() >= 4, "start records missing");
  const size_t n0 = starts.size() - 4;
  for (size_t i = 0; i < 4; ++i) {
    const StartRec& s = starts[n0 + i];
    CHECK(s.has_tune);
    CHECK(!s.keep);
    CHECK_EQ(s.backend, want[i]);
    CHECK_EQ(s.runner, want[i] == "aaa" ? std::string("zzz") : std::string("aaa"));
    CHECK_NEAR(s.ratio, 1.0, 1e-9, "tie ratio must be exactly 1.0");
  }
}

int main(int argc, char** argv) {
  itest::resolve_bins(argv[0]);
  return llmp::test::run_all(argc > 1 ? argv[1] : nullptr);
}
