// tests/integration — test_persist_bindings (M6f, self-tuning.md §7,
// llmp-spec §5.6, decision #38): affinity bindings ride the SAME atomic
// state doc (root-level additive `bindings` array) and reload through the
// normal index() path on restart.
//
// Pinned here:
//   A) RESTART KEEPS A BINDING — and the proof is a HINT FLIP: boot 1 places
//      prompt P on the box with the better hint; boot 2 flips the hints, so
//      cold placement would move P, yet the reloaded binding direct-admits
//      the ORIGINAL box (binding beats placement ⇒ reload is live). The
//      doc itself is asserted: array entry keyed by backend NAME with 32-
//      nibble hex full/chain and age_s — hash-only (privacy invariant).
//   B) EXPIRY DROPS AT LOAD — a binding older than --session-ttl (save age +
//      restart gap, integer wall seconds) never enters the index; the TTL
//      sweep keeps runtime ownership, the load filter owns disk-stale rows.
//      Test sleeps past the TTL between shutdown-save and the next boot so
//      the wall gap alone crosses the boundary — no sweep timing races.
//   C) FLAG OFF ⇒ array IGNORED — a file written WITH --persist-bindings,
//      read by a boot WITHOUT it, seeds nothing (and old binaries simply
//      ignore the unknown root key: ver stays 1, additive-both-ways #34).
#include "proc_env.hpp"

#include <llmp/test/test.hpp>

#include <fstream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace itest;

std::string body(const std::string& content) {
  return std::string("{\"model\":\"mock-model\",\"messages\":[{\"role\":\"user\","
                     "\"content\":\"") +
         content + "\"}],\"stream\":false}";
}

std::string slurp(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  return std::string((std::istreambuf_iterator<char>(in)),
                     std::istreambuf_iterator<char>());
}

// One request to completion; returns the X-LLMP-Backend placement decision.
std::string chat(uint16_t port, const std::string& prompt) {
  RawConn c;
  REQUIRE_MSG(c.connect(port), "client connect failed");
  REQUIRE(c.post("/v1/chat/completions", body(prompt)));
  REQUIRE_MSG(c.await_complete(latency(30000)), "request did not complete");
  REQUIRE_MSG(c.status() == 200, "chat not 200");
  return c.header("X-LLMP-Backend");
}

int bindings_of(uint16_t port) {
  const Value st = stats(port);
  return static_cast<int>(st.at("bindings").as_int(-1));
}

// Two mocks, both REAL 60 t/s; the SPEED HINTS are per boot — flipping them
// between boots is the trick that makes A/C prove the binding, not the hint.
struct Fleet {
  Fleet()
      : alpha{{"--port", "0", "--slots", "2", "--speed", "60", "--tokens", "30"}},
        beta{{"--port", "0", "--slots", "2", "--speed", "60", "--tokens", "30"}} {
    REQUIRE_MSG(alpha.started() && beta.started(), "mockllama spawn failed");
  }
  std::unique_ptr<LmpProc> boot(uint32_t ahint, uint32_t bhint,
                                const std::string& state, bool persist,
                                const std::vector<std::string>& extra) {
    std::vector<std::string> args{
        "--port", "0", "--tune", "observe", "--state-save-interval", "0",
        "--backend",
        "alpha=http://127.0.0.1:" + std::to_string(alpha.port()) +
            ",slots=2,speed=" + std::to_string(ahint),
        "--backend",
        "beta=http://127.0.0.1:" + std::to_string(beta.port()) +
            ",slots=2,speed=" + std::to_string(bhint),
        "--state-file", state};
    if (persist) args.emplace_back("--persist-bindings");
    for (const auto& e : extra) args.push_back(e);
    auto p = std::make_unique<LmpProc>(args);
    REQUIRE_MSG(p->port() != 0, "llmp boot failed:\n" + p->log_contents());
    REQUIRE_MSG(wait_backends_healthy(p->port(), latency(15000)),
                "backends never healthy:\n" + p->log_contents());
    return p;
  }
  MockProc alpha;
  MockProc beta;
};

std::string is_hex32(const std::string& s) {
  if (s.size() != 32) return "length " + std::to_string(s.size());
  for (const char c : s)
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
      return "non-lowercase-hex byte";
  return "";
}

std::string hex32(char fill) { return std::string(32, fill); }  // any hex char

// TEST C pins (hardening pass): a hand-edited/corrupt/tampered state file can
// NEVER abort boot or poison the index — every malformed bindings row is
// DROPPED, good rows still restore. Covers: empty session, unknown backend,
// bad full hex, empty chain, non-array chain, non-string chain element,
// non-object element, and a chain past the reload cap (4097 entries — the
// writer's own cap is 64 (#28), so this is a tamper, not a future format).
// Accepted leniencies pinned too: UPPERCASE hex, missing age_s ⇒ fresh.
TEST(persist_bindings_corrupt_rows_are_dropped_not_fatal) {
  Fleet f;
  TempPath state("bindings-corrupt");
  {  // hand the next boot a hostile doc: valid skeleton, rotten rows
    std::string big_chain;
    for (int i = 0; i < 4097; ++i)
      big_chain += (i ? "," : "") + std::string("\"") + hex32('a') + "\"";
    const std::string doc =
        R"({"ver":1,"backends":{},"bindings":[)"
        R"({"session":"p1","backend":"alpha","full":")" + hex32('1') +
        R"(","chain":[")" + hex32('2') + R"("],"age_s":0.5},)"
        R"({"session":"","backend":"alpha","full":")" + hex32('1') +
        R"(","chain":[")" + hex32('2') + R"("],"age_s":0},)"
        R"({"session":"p2","backend":"ghost","full":")" + hex32('1') +
        R"(","chain":[")" + hex32('2') + R"("],"age_s":0},)"
        R"({"session":"p3","backend":"beta","full":"zz","chain":[")" +
        hex32('2') + R"("],"age_s":0},)"
        R"({"session":"p4","backend":"beta","full":")" + hex32('1') +
        R"(","chain":[],"age_s":0},)"
        R"({"session":"p5","backend":"beta","full":"1234567890ABCDEF1234567890ABCDEF",)"
        R"("chain":[")" + hex32('2') + R"("],"age_s":0},)"
        R"({"session":"p6","backend":"beta","full":")" + hex32('1') +
        R"(","chain":[")" + hex32('2') + R"(",7],"age_s":0},)"
        R"({"session":"p7","backend":"beta","full":")" + hex32('1') +
        R"(","chain":"nope","age_s":0},)"
        R"("junk",)"
        R"({"session":"p8","backend":"beta","full":")" + hex32('1') +
        R"(","chain":[")" + hex32('2') + R"("]},)"
        R"({"session":"p9","backend":"beta","full":")" + hex32('1') +
        R"(","chain":[)" + big_chain + R"(],"age_s":0}]})";
    std::ofstream out(state.path(), std::ios::binary | std::ios::trunc);
    REQUIRE(out.good());
    out << doc;
    REQUIRE(out.good());
  }
  {
    const std::unique_ptr<LmpProc> b = f.boot(60, 60, state.path(), true, {});
    // 3 survive (p1, p5 uppercase, p8 age-lenient); 8 rot rows dropped.
    CHECK_EQ_MSG(bindings_of(b->port()), 3,
                 ("corrupt rows must degrade per-row:\n" + b->log_contents())
                     .c_str());
    CHECK_CONTAINS(b->log_contents(), "bindings restored 3, dropped 8");
    CHECK_EQ(b->terminate(), 0);
  }
}

}  // namespace

TEST(persist_bindings_restart_replays_binding) {
  Fleet f;
  TempPath state("bindings-state");
  const std::string prompt = "the one pinned conversation " + std::string(400, 'q');

  // ---- boot 1: beta has the better hint ⇒ placement puts P there; the
  // shutdown-drain save writes the doc AND the bindings array.
  {
    const std::unique_ptr<LmpProc> b1 = f.boot(60, 300, state.path(), true, {});
    CHECK_EQ(chat(b1->port(), prompt), std::string("beta"));  // hint-driven
    REQUIRE_MSG(bindings_of(b1->port()) == 1, "binding never formed");
    CHECK_EQ(b1->terminate(), 0);
  }

  // ---- doc shape (hash-only, additive key, ver 1): assert BEFORE reuse.
  {
    const auto parsed = llmp::json::parse(slurp(state.path()));
    const Value* v = std::get_if<Value>(&parsed);
    REQUIRE(v != nullptr);
    CHECK_EQ(v->at("ver").as_int(0), int64_t{1});
    const Value& arr = v->at("bindings");
    REQUIRE_MSG(arr.is_array() && arr.size() == 1,
                ("bindings array wrong:\n" + slurp(state.path())).c_str());
    const Value& e = arr.at(size_t{0});
    CHECK(std::string(e.at("session").as_string()).rfind("p", 0) == 0);  // p<hex>
    CHECK_EQ(e.at("backend").as_string(), std::string("beta"));  // NAME key
    CHECK_EQ(is_hex32(std::string(e.at("full").as_string())), std::string());
    REQUIRE(e.at("chain").is_array() && e.at("chain").size() >= 1);
    CHECK_EQ(is_hex32(std::string(e.at("chain").at(size_t{0}).as_string())),
             std::string());
    CHECK(e.at("age_s").is_number());
  }

  // ---- boot 2: HINTS FLIPPED — cold placement would move P to alpha, but
  // the reloaded binding direct-admits beta (chain hit → binding, §5.2).
  {
    const std::unique_ptr<LmpProc> b2 = f.boot(300, 60, state.path(), true, {});
    REQUIRE_MSG(bindings_of(b2->port()) == 1,
                "bindings did not survive the restart");
    CHECK_EQ_MSG(chat(b2->port(), prompt), std::string("beta"),
                 "reloaded binding lost to flipped placement hints — reload "
                 "is not driving placement");
    CHECK_EQ(b2->terminate(), 0);
  }

  // ---- boot 3: file still carries the array, but the FLAG IS OFF ⇒ index
  // stays empty and plain placement (alpha, better hint) decides.
  {
    const std::unique_ptr<LmpProc> b3 = f.boot(300, 60, state.path(), false, {});
    CHECK_EQ_MSG(bindings_of(b3->port()), 0,
                 "flagless boot must ignore the bindings array");
    CHECK_EQ_MSG(chat(b3->port(), prompt), std::string("alpha"),
                 "flagless boot should place by the (flipped) hints");
    CHECK_EQ(b3->terminate(), 0);
  }
}

TEST(persist_bindings_expiry_drops_at_load) {
  Fleet f;
  TempPath state("bindings-ttl");
  const std::string prompt = "ttl racing conversation " + std::string(200, 'w');

  {  // bind under a 1 s session TTL, save, then let the WALL GAP age it out
    const std::unique_ptr<LmpProc> b1 =
        f.boot(60, 300, state.path(), true, {"--session-ttl", "1"});
    CHECK_EQ(chat(b1->port(), prompt), std::string("beta"));
    CHECK_EQ(b1->terminate(), 0);
    // The load filter charges save-age + restart-gap against the TTL; make
    // the gap alone cross the boundary (wall_epoch is integer seconds).
    std::this_thread::sleep_for(std::chrono::seconds(2));
    // The row must be IN the file — else the drop below would only prove
    // the sweep (save-time ownership) rather than the load filter.
    const auto parsed = llmp::json::parse(slurp(state.path()));
    const Value* v = std::get_if<Value>(&parsed);
    REQUIRE(v != nullptr);
    REQUIRE_MSG(v->at("bindings").is_array() && v->at("bindings").size() == 1,
                ("binding must survive into the save:\n" + slurp(state.path()))
                    .c_str());
  }
  {  // boot with the SAME 1 s TTL: save-age + gap ≥ TTL ⇒ row is disk-stale
    // ⇒ index starts EMPTY. (A boot with a longer TTL would legitimately
    // consider the row fresh — the filter follows the RUNNING config.)
    const std::unique_ptr<LmpProc> b2 =
        f.boot(300, 60, state.path(), true, {"--session-ttl", "1"});
    CHECK_EQ_MSG(bindings_of(b2->port()), 0,
                 "expired binding must not reload (TTL owns eviction)");
    CHECK_EQ_MSG(chat(b2->port(), prompt), std::string("alpha"),
                 "no binding ⇒ the better hint places");
    CHECK_EQ(b2->terminate(), 0);
  }
}

int main(int argc, char** argv) {
  itest::resolve_bins(argv[0]);
  return llmp::test::run_all(argc > 1 ? argv[1] : nullptr);
}
