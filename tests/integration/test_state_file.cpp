// tests/integration — test_state_file (M6b, self-tuning.md §6, llmp-spec
// §5.6): --state-file persistence across restarts of the real binaries.
//
// Pinned here:
//   * every boot carries --tune=observe (M6c, decision #35): at the default
//     --tune=off the perf pipeline — and therefore persistence — is fully
//     unwired, and validate() rejects --state-file there;
//   * --state-save-interval 0 ⇒ NOTHING is written while running; the
//     shutdown drain writes {ver, saved_ts, backends} atomically (no .tmp
//     litter); backend entries carry the url identity stamp;
//   * ticker cadence: --state-save-interval 0.2 lands a save WHILE running
//     (file reflects new traffic before any terminate);
//   * restart seeds /stats.perf before any request: counters + the tps VALUE
//     survive; weights age out (samples ≥ 1, may truncate down — §6 discount);
//   * merge on restart: counter continues (2 → 3 requests), EWMA stays 20;
//   * URL change for a backend NAME discards its stats (decision #30);
//   * corrupt file ⇒ INFO cold start, process healthy, exit 0 — never fatal;
//   * a stray `.tmp` (crash between write and rename) is ignored at load and
//     overwritten by the next save (plan §8 crash matrix, phase E).
#include "proc_env.hpp"

#include <llmp/test/test.hpp>

#include <cmath>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

namespace {

using namespace itest;

std::string body(std::string_view content) {
  return std::string("{\"model\":\"mock-model\",\"messages\":[{\"role\":\"user\","
                     "\"content\":\"") +
         std::string(content) + "\"}],\"stream\":false}";
}

std::string slurp(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  return std::string((std::istreambuf_iterator<char>(in)),
                     std::istreambuf_iterator<char>());
}

int64_t file_requests(const std::string& path) {
  const auto parsed = llmp::json::parse(slurp(path));
  const auto* v = std::get_if<Value>(&parsed);
  if (v == nullptr || !v->is_object()) return -1;
  return v->at("backends").at("solo").at("requests").as_int(-1);
}

void send_one(uint16_t port, const std::string& prompt) {
  RawConn c;
  REQUIRE_MSG(c.connect(port), "client connect failed");
  REQUIRE(c.post("/v1/chat/completions", body(prompt)));
  REQUIRE_MSG(c.await_complete(latency(30000)), "request did not complete");
}

}  // namespace

TEST(state_file_persistence_round_trip) {
  MockProc solo{{"--port", "0", "--slots", "2", "--speed", "20", "--tokens", "30"}};
  REQUIRE_MSG(solo.started(), "mockllama spawn failed");
  const std::string mock_url = "http://127.0.0.1:" + std::to_string(solo.port());
  TempPath state("state");

  // ---- A: cold boot, traffic, shutdown-drain save (interval 0 = none else) ----
  {
    const std::vector<std::string> args{
        "--port", "0", "--tune", "observe", "--backend", "solo=" + mock_url + ",slots=2,speed=20",
        "--state-file", state.path(), "--state-save-interval", "0"};
    const std::unique_ptr<LmpProc> llmp = std::make_unique<LmpProc>(args);
    REQUIRE_MSG(llmp->port() != 0, "boot A: " + llmp->log_contents());
    REQUIRE_MSG(wait_backends_healthy(llmp->port(), latency(15000)),
                "A never healthy:\n" + llmp->log_contents());
    send_one(llmp->port(), "state alpha one");
    send_one(llmp->port(), "state beta two");
    CHECK_TRUE(slurp(state.path()).empty());  // interval 0 ⇒ nothing yet
    CHECK_EQ(llmp->terminate(), 0);           // final drain save
  }
  {  // the file is the versioned document, with the identity stamp
    const std::string text = slurp(state.path());
    REQUIRE_MSG(!text.empty(), "shutdown save missing");
    const auto parsed = llmp::json::parse(text);
    const Value* root = std::get_if<Value>(&parsed);
    REQUIRE_MSG(root != nullptr, "state file not JSON: " + text);
    CHECK_EQ(root->at("ver").as_int(0), int64_t{1});
    CHECK_TRUE(root->at("saved_ts").as_double(0.0) > 1e9);  // wall epoch secs
    const Value& b = root->at("backends").at("solo");
    CHECK_EQ(b.at("requests").as_int(0), int64_t{2});
    CHECK_EQ(b.at("url").as_string(), mock_url);
    CHECK_TRUE(b.at("age_s").is_number());
    REQUIRE(b.at("tps_by_k").is_array());
    REQUIRE(b.at("tps_by_k").size() == 1);  // everything ran at k=1
    const Value& bin = b.at("tps_by_k").at(size_t{0});
    CHECK_EQ(bin.at("k").as_int(0), int64_t{1});
    CHECK_EQ(bin.at("tps").as_double(0.0), 20.0);
    CHECK_EQ(b.at("prefill").at("samples").as_int(0), int64_t{2});
  }
  CHECK_FALSE(std::filesystem::exists(state.path() + ".tmp"));  // atomic swap

  // ---- B: restart seeds /stats.perf BEFORE traffic; ticker save cadence ----
  {
    const std::vector<std::string> args{
        "--port", "0", "--tune", "observe", "--backend", "solo=" + mock_url + ",slots=2,speed=20",
        "--state-file", state.path(), "--state-save-interval", "0.2"};
    const std::unique_ptr<LmpProc> llmp = std::make_unique<LmpProc>(args);
    REQUIRE_MSG(llmp->port() != 0, "boot B: " + llmp->log_contents());
    REQUIRE_MSG(wait_backends_healthy(llmp->port(), latency(15000)),
                "B never healthy:\n" + llmp->log_contents());
    const Value st = stats(llmp->port());
    REQUIRE(st.has("perf"));
    const Value& bs = st.at("perf").at("backends");
    REQUIRE_MSG(bs.has("solo"), "not seeded:\n" + llmp->log_contents());
    CHECK_EQ(bs.at("solo").at("requests").as_int(0), int64_t{2});
    const Value& bin = bs.at("solo").at("tps_by_k").at(size_t{0});
    CHECK_EQ(bin.at("tps").as_double(0.0), 20.0);  // VALUE survives the load
    CHECK_TRUE(bin.at("samples").as_int(0) >= 1);  // weight aged, still alive
    CHECK_FALSE(bin.at("hot").as_bool(true));      // 2 samples ≪ the hot gate

    send_one(llmp->port(), "state gamma three");
    // ticker at --state-save-interval 0.2 (tick floor 1 s) must persist the
    // NEW request while still running:
    REQUIRE_MSG(wait_until([&] { return file_requests(state.path()) == 3; },
                           latency(15000)),
                "ticker save never landed; log:\n" + llmp->log_contents());
    CHECK_EQ(llmp->terminate(), 0);
  }
  {  // merged counter + stable EWMA after the post-restart sample
    CHECK_EQ(file_requests(state.path()), int64_t{3});
    const auto parsed = llmp::json::parse(slurp(state.path()));
    const Value* root = std::get_if<Value>(&parsed);
    REQUIRE(root != nullptr);
    const Value& bin = root->at("backends").at("solo").at("tps_by_k").at(size_t{0});
    CHECK_EQ(bin.at("tps").as_double(0.0), 20.0);  // constant 20 stays 20
    CHECK_TRUE(bin.at("samples").as_int(0) >= 2);  // aged + 1 new
  }

  // ---- C: URL change for the same NAME discards the stats (decision #30) ----
  {
    // Port 1: privileged, nothing can be listening there — the NAME stays,
    // the URL differs ⇒ §6 discards the stats.
    const std::string bogus = "http://127.0.0.1:1";
    const std::vector<std::string> args{
        "--port", "0", "--tune", "observe", "--backend", "solo=" + bogus + ",slots=2,speed=20",
        "--state-file", state.path(), "--state-save-interval", "0"};
    const std::unique_ptr<LmpProc> llmp = std::make_unique<LmpProc>(args);
    REQUIRE_MSG(llmp->port() != 0, "boot C: " + llmp->log_contents());
    const Value st = stats(llmp->port());
    REQUIRE(st.has("perf"));
    CHECK_FALSE(st.at("perf").at("backends").has("solo"));  // discarded (§6)
    CHECK_TRUE(llmp->log_contents().find("discarded") != std::string::npos);
    CHECK_EQ(llmp->terminate(), 0);
  }

  // ---- D: corrupt file ⇒ INFO cold start, healthy serve, never fatal ----
  {
    {
      std::ofstream out(state.path(), std::ios::binary | std::ios::trunc);
      out << "}{ not json {{{";
    }
    const std::vector<std::string> args{
        "--port", "0", "--tune", "observe", "--backend", "solo=" + mock_url + ",slots=2,speed=20",
        "--state-file", state.path(), "--state-save-interval", "0"};
    const std::unique_ptr<LmpProc> llmp = std::make_unique<LmpProc>(args);
    REQUIRE_MSG(llmp->port() != 0, "boot D: " + llmp->log_contents());
    REQUIRE_MSG(wait_backends_healthy(llmp->port(), latency(15000)),
                "D never healthy:\n" + llmp->log_contents());
    const Value st = stats(llmp->port());
    REQUIRE(st.has("perf"));
    CHECK_FALSE(st.at("perf").at("backends").has("solo"));
    CHECK_TRUE(llmp->log_contents().find("cold start") != std::string::npos);
    send_one(llmp->port(), "state delta four");  // serving is unimpaired
    CHECK_EQ(llmp->terminate(), 0);
    CHECK_EQ(file_requests(state.path()), int64_t{1});  // file rewrote clean
  }

  // ---- E: stray .tmp (crash between write and rename) never confuses ----
  //      the loader — the main file stays authoritative, and the next save
  //      overwrites the litter via the atomic rename (plan §8 crash matrix).
  {
    {
      std::ofstream junk(state.path() + ".tmp", std::ios::binary | std::ios::trunc);
      junk << "half a document {{{";
    }
    const std::vector<std::string> args{
        "--port", "0", "--tune", "observe", "--backend", "solo=" + mock_url + ",slots=2,speed=20",
        "--state-file", state.path(), "--state-save-interval", "0"};
    const std::unique_ptr<LmpProc> llmp = std::make_unique<LmpProc>(args);
    REQUIRE_MSG(llmp->port() != 0, "boot E: " + llmp->log_contents());
    REQUIRE_MSG(wait_backends_healthy(llmp->port(), latency(15000)),
                "E never healthy:\n" + llmp->log_contents());
    const Value st = stats(llmp->port());
    REQUIRE(st.has("perf"));
    REQUIRE_MSG(st.at("perf").at("backends").has("solo"),
                "stray .tmp broke the load:\n" + llmp->log_contents());
    CHECK_EQ(st.at("perf").at("backends").at("solo").at("requests").as_int(0),
             int64_t{1});  // D's document seeded — junk ignored
    CHECK_EQ(llmp->terminate(), 0);   // final save renames over the litter
    CHECK_FALSE(std::filesystem::exists(state.path() + ".tmp"));
  }

  CHECK_EQ(solo.terminate(), 0);
}

int main(int argc, char** argv) {
  itest::resolve_bins(argv[0]);
  return llmp::test::run_all(argc > 1 ? argv[1] : nullptr);
}
