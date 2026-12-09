#pragma once
#include <atomic>
#include <map>
#include <string>
#include <variant>

#include <llmp/core/affinity.hpp>
#include <llmp/core/backend.hpp>
#include <llmp/core/router.hpp>
#include <llmp/http/message.hpp>
#include <llmp/http/server.hpp>
#include <llmp/json/json.hpp>
#include <llmp/llamacpp/adapter.hpp>
#include <llmp/proxy/ui.hpp>  // StreamSlots member (ui.hpp never includes this)
#include <llmp/status/model.hpp>
#include <llmp/status/view.hpp>
#include <llmp/util/options.hpp>

namespace llmp::perf { class PerfModel; }  // fwd: Deps carries it by pointer

namespace llmp::proxy::ui { class StreamSlots; }  // fwd: Deps carries it by pointer

namespace llmp::proxy {

class Pipeline {
 public:
  struct Deps {
    core::Router& router; core::AffinityIndex& affinity;
    core::BackendRegistry& registry; llamacpp::ModelRegistry& models;
    status::StatusModel& status_model;      // /stats snapshot source (§5.4)
    const util::Options& opts;
    std::map<std::string, http::Client*> clients_by_backend;  // keyed by name
    std::atomic<bool>& stop_requested;
    // M6a self-tuning wiring (modules/perf.md §5, decision #33). BOTH null
    // (default) ⇒ behavior byte-identical to v0.1.1: events flow to the
    // StatusModel only and /stats carries no "perf" section.
    status::StatusSink* event_tap = nullptr;  // receives every event too
    const perf::PerfModel* perf = nullptr;    // merged as /stats["perf"]
    // Display-only /stats envelope values (version, bound address, uptime,
    // dashboard config). Filled by the app AFTER listen() — which is why the
    // Pipeline is constructed after the socket is bound (§1.4 order): the
    // envelope must not need a mutable meta the handler could read mid-update.
    status::StatsMeta meta;
  };
  explicit Pipeline(Deps);
  void handle(http::Request&&, http::Server::Sink&);   // the http::Server handler

 private:
  Deps deps_;
  // Every emit goes here: StatusModel always, plus the tap when wired. The
  // vector is built ONCE in the ctor — the hot path allocates nothing.
  status::FanoutSink bus_;
  // Live SSE streams, capped by --ui-max-streams. A member (not Deps state)
  // because it is per-server by nature: exactly one Pipeline is handling every
  // request for the life of the process, so the counter needs no wiring and a
  // test harness cannot forget to give it one.
  ui::StreamSlots streams_;
};

// Extracted pieces exposed for unit testing:
struct Classified {                 // step 2–3 of the lifecycle
  enum class Kind {
    ChatCompletions, Completions,   // the proxy lanes
    Models, Health, Stats,          // served locally, JSON
    StatsStream,                    // GET /stats/stream (SSE, v0.3)
    Ui,                             // GET /ui + the embedded assets (v0.3)
    Index,                          // GET / → redirect to /ui (v0.3)
    Unknown
  };
  Kind kind; bool wants_stream;     // body.stream == true — honored for BOTH
                                    // chat and completions (same relay path);
                                    // false for non-proxyable kinds
};
Classified classify(const http::Request&);
struct StatsQuery {                  // GET /stats?... (llmp-spec §5.3, v0.3)
  uint64_t since = 0;                // events[] starts after this delivery seq
  bool full = true;                  // false for ?view=core
  bool want_events = false;          // ?since= was present at all
};
StatsQuery parse_stats_query(std::string_view query);
std::variant<json::Value, std::string /*400 msg*/> parse_body(
    const http::Request&, size_t max_json_bytes);
void translate_reject(core::Reject, std::string_view detail,
                      int& status, json::Value& body);   // 429/503 OpenAI-shaped

}  // namespace llmp::proxy
