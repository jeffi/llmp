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
#include <llmp/status/model.hpp>
#include <llmp/util/options.hpp>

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
  };
  explicit Pipeline(Deps);
  void handle(http::Request&&, http::Server::Sink&);   // the http::Server handler

 private:
  Deps deps_;
};

// Extracted pieces exposed for unit testing:
struct Classified {                 // step 2–3 of the lifecycle
  enum class Kind { ChatCompletions, Completions, Models, Health, Stats, Unknown };
  Kind kind; bool wants_stream;     // body.stream == true — honored for BOTH
                                    // chat and completions (same relay path);
                                    // false for non-proxyable kinds
};
Classified classify(const http::Request&);
std::variant<json::Value, std::string /*400 msg*/> parse_body(
    const http::Request&, size_t max_json_bytes);
void translate_reject(core::Reject, std::string_view detail,
                      int& status, json::Value& body);   // 429/503 OpenAI-shaped

}  // namespace llmp::proxy
