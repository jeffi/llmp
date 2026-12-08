// llamacpp Adapter — everything llama.cpp-specific on the control plane
// (llamacpp.md §1–§3). Every call rides http::Client::probe / probe_post:
// DEDICATED (non-pooled) connections with the ENTIRE transaction bounded by
// Config::probe_timeout; nothing here touches the keep-alive pool or the
// 600 s non-stream REQUEST read timeout (llmp-spec §8). No threads, no
// util::now() — `now` is injected everywhere the spec pins time (probe
// debounce, erase gauges); probe_health's `now` flows straight into
// Router::on_health.
#include <llmp/llamacpp/adapter.hpp>

#include <cstddef>
#include <string>
#include <utility>
#include <variant>

#include <llmp/json/json.hpp>

namespace llmp::llamacpp {

namespace {

// Client::Error → the stable name the operator sees in last_error (§4:
// "conn refused → unhealthy 'ConnectRefused'").
const char* client_error_name(http::Client::Error e) {
  switch (e) {
    case http::Client::Error::ConnectRefused: return "ConnectRefused";
    case http::Client::Error::ConnectTimeout: return "ConnectTimeout";
    case http::Client::Error::ConnectDns:     return "ConnectDns";
    case http::Client::Error::TlsUnsupported: return "TlsUnsupported";
    case http::Client::Error::SendFailed:     return "SendFailed";
    case http::Client::Error::RecvEof:        return "RecvEof";
    case http::Client::Error::RecvTimeout:    return "RecvTimeout";
    case http::Client::Error::BadResponse:    return "BadResponse";
    case http::Client::Error::TooManyConns:   return "TooManyConns";
  }
  return "ClientError";
}

std::string bytes_to_string(const llmp::http::Bytes& b) {
  return std::string(reinterpret_cast<const char*>(b.data()), b.size());  // NOLINT
}

// Body snippet for error strings: prefer {"error":{"message":...}} (llama.cpp
// shape, llamacpp §1), else the raw body; capped so a wedged proxy can never
// blow up a log line.
std::string body_snippet(const llmp::http::Bytes& body) {
  std::string text = bytes_to_string(body);
  const auto parsed = json::parse(text);
  if (const auto* v = std::get_if<json::Value>(&parsed); v && v->is_object()) {
    const json::Value& err = v->at("error");
    if (err.is_object() && err.at("message").is_string()) {
      text = std::string(err.at("message").as_string());
    }
  }
  if (text.size() > 160) text.resize(160);
  return text;
}

std::string status_text(int status, const llmp::http::Bytes& body) {
  std::string out = "HTTP " + std::to_string(status);
  const std::string snippet = body_snippet(body);
  if (!snippet.empty()) out += ": " + snippet;
  return out;
}

}  // namespace

Adapter::Adapter(BackendId id, http::Client& client, status::StatusSink* sink,
                 util::LogLevel level)
    : id_(id), client_(client), sink_(sink), level_(level) {}

bool Adapter::probe_health(util::TimePoint /*now*/, std::string& err) {
  // GET /health: 200 → healthy immediately; anything else → unhealthy
  // immediately (§3 flapping — no consecutive-failure GATE, the counter is
  // diagnostic text only).
  const auto res = client_.probe("/health", http::Headers{});
  if (const auto* resp = std::get_if<http::Response>(&res)) {
    if (resp->status == 200) {
      consecutive_fails_ = 0;
      err.clear();
      return true;
    }
    err = status_text(resp->status, resp->body);
  } else {
    err = client_error_name(std::get<http::Client::Error>(res));
  }
  ++consecutive_fails_;
  err += " (" + std::to_string(consecutive_fails_) + " consecutive)";
  return false;
}

std::optional<std::vector<std::string>> Adapter::refresh_models(std::string& err) {
  // GET /v1/models → {"object":"list","data":[{"id":...},...]} (§1). A
  // failure (transport, non-200, wrong shape) is nullopt: the caller keeps
  // the previous document (§3).
  const auto res = client_.probe("/v1/models", http::Headers{});
  const auto* resp = std::get_if<http::Response>(&res);
  if (!resp) {
    err = client_error_name(std::get<http::Client::Error>(res));
    return std::nullopt;
  }
  if (resp->status != 200) {
    err = status_text(resp->status, resp->body);
    return std::nullopt;
  }
  const auto parsed = json::parse(bytes_to_string(resp->body));
  const json::Value* root = std::get_if<json::Value>(&parsed);
  if (!root || !root->is_object() || !root->at("data").is_array()) {
    err = "malformed /v1/models payload";
    return std::nullopt;
  }
  std::vector<std::string> ids;
  for (const json::Value& e : root->at("data").elems()) {
    if (e.is_object() && e.at("id").is_string()) {
      ids.emplace_back(e.at("id").as_string());
    }
  }
  return ids;
}

Adapter::SlotsRead Adapter::read_slots(std::vector<SlotInfo>* out,
                                       int* http_status,
                                       std::string& err) const {
  // GET /slots (§1). Schema drift (§3): unknown fields ignored, missing
  // fields default per SlotInfo, n_cache ABSENT → -1 (unknown).
  const auto res = client_.probe("/slots", http::Headers{});
  const auto* resp = std::get_if<http::Response>(&res);
  if (!resp) {
    err = client_error_name(std::get<http::Client::Error>(res));
    return SlotsRead::Failed;
  }
  if (http_status) *http_status = resp->status;
  if (resp->status == 501) {  // --slots disabled → NOT an error state (§2)
    err = "slots endpoint disabled (HTTP 501)";
    return SlotsRead::Unsupported;
  }
  if (resp->status != 200) {
    err = status_text(resp->status, resp->body);
    return SlotsRead::Failed;
  }
  const auto parsed = json::parse(bytes_to_string(resp->body));
  const json::Value* arr = std::get_if<json::Value>(&parsed);
  if (!arr || !arr->is_array()) {  // non-array garbage → nullopt (§4)
    err = "malformed /slots payload (not an array)";
    return SlotsRead::Failed;
  }
  for (const json::Value& e : arr->elems()) {
    if (!e.is_object()) continue;  // garbage elements ignored
    SlotInfo s;
    // `id` is a number in every build seen so far. llama.cpp groups slots when
    // it runs --parallel > 1, where the field becomes an array of the grouped
    // ids; the group is still one column, so its first id names it (an array
    // read as a number would silently number every column #0).
    const json::Value& idv = e.at("id");
    s.id = (idv.is_array() && !idv.elems().empty()) ? idv.elems().front().as_int()
                                                    : idv.as_int();
    // Two vocabularies answer GET /slots. The modern one: state="idle"|
    // "processing" alongside n_prompt/n_cache/n_predict/cache_prompt. The older
    // one, seen live on builds whose /slots is rewritten by a wrapper, answers
    // is_processing alongside n_prompt_tokens and carries NO cache counter at
    // all. Read whichever is present and never answer for the one that is not —
    // an absent n_cache stays -1, so the panel draws an unknown bar rather than
    // an empty cache, and the page says which counter a bar came from.
    // The two vocabularies also SEE different phases, measured live: modern
    // `state` stays "processing" through decoding, while `is_processing`
    // answers true only while the slot is PROMPT-PROCESSING — a live Strata
    // fleet held it true for the whole 16 s prefill of a 90k-token prompt and
    // false for an entire 500-token decode. Translating it to
    // processing|idle therefore invents an "idle" for every decoding slot;
    // `prefill_only` carries that gap onward so the page can say "sees prefill
    // only" instead of letting "idle" testify for a busy box.
    if (e.has("state")) {
      s.state = std::string(e.at("state").as_string());
    } else if (e.has("is_processing")) {
      s.state = e.at("is_processing").as_bool(false) ? "processing" : "idle";
      s.prefill_only = true;
    }
    s.n_ctx = e.at("n_ctx").as_int();
    // n_prompt follows the n_cache rule (§3): absent is UNKNOWN (-1), not zero.
    // A slot whose backend reports `n_prompt_tokens: 0` is empty; a slot that
    // reported nothing is not, and the panel must not print "0 tok" for it.
    s.n_prompt = e.has("n_prompt") ? e.at("n_prompt").as_int()
               : e.has("n_prompt_tokens") ? e.at("n_prompt_tokens").as_int()
                                          : -1;
    // §3: n_cache absent → -1 (unknown). An unknown-cache idle slot still
    // gets erased — safe: a new session never expects cached content.
    s.n_cache = e.has("n_cache") ? e.at("n_cache").as_int() : -1;
    s.n_predict = e.at("n_predict").as_int();
    s.cache_prompt = e.at("cache_prompt").as_bool(false);
    s.prompt_id = std::string(e.at("prompt_id").as_string());
    out->push_back(std::move(s));
  }
  return SlotsRead::Ok;
}

std::optional<std::vector<SlotInfo>> Adapter::get_slots(std::string& err) {
  std::vector<SlotInfo> out;
  int status = 0;
  if (read_slots(&out, &status, err) != SlotsRead::Ok) return std::nullopt;
  return out;
}

Adapter::SlotsRead Adapter::read_slots(std::vector<SlotInfo>& out,
                                       std::string& err) {
  // A 501 is permanent for this backend, so stop paying a probe for it (§3): the
  // KV panel keeps saying "unsupported" from the recorded state, and a poller
  // that re-asked every 2 s would be polling a backend that has already told us
  // the answer.
  if (slots_unsupported()) {
    err = "slots endpoint disabled (HTTP 501)";
    return SlotsRead::Unsupported;
  }
  int status = 0;
  const SlotsRead rc = read_slots(&out, &status, err);
  if (rc == SlotsRead::Unsupported) note_slots_unsupported();
  return rc;
}

int Adapter::erase_idle_slots(std::string& err, util::TimePoint now) {
  err.clear();
  if (slots_unsupported()) return 0;  // 501 seen already: stop attempting (§3)
  if (has_erase_attempt_ && now - last_erase_attempt_ < kEraseDebounce) {
    return 0;  // debounced per backend, ≤ once per tick_interval (§3)
  }
  last_erase_attempt_ = now;
  has_erase_attempt_ = true;

  std::vector<SlotInfo> slots;
  int status = 0;
  switch (read_slots(&slots, &status, err)) {
    case SlotsRead::Unsupported:
      note_slots_unsupported();
      if (sink_) {
        sink_->emit(status::EvAlert{
            "slots_unsupported", util::LogLevel::Warn,
            "backend " + std::to_string(id_) +
                ": /slots answered 501 — erase-on-evict disabled for it"});
      }
      return 0;
    case SlotsRead::Failed:
      if (sink_) {
        sink_->emit(status::EvAlert{"erase_failed", util::LogLevel::Warn,
                                    "backend " + std::to_string(id_) +
                                        ": /slots read failed: " + err});
      }
      return 0;
    case SlotsRead::Ok:
      break;
  }

  int erased = 0;
  for (const SlotInfo& s : slots) {
    // Policy (§2): state=="idle" AND shows cached content
    // (n_cache > 0 || n_prompt > 0). n_cache == -1 (absent) is UNKNOWN and
    // erases too (§3); n_cache == 0 && n_prompt == 0 means nothing cached.
    // NEVER a processing/paused slot.
    if (s.state != "idle") continue;
    if (s.n_cache == 0 && s.n_prompt <= 0) continue;
    const std::string path = "/slots/" + std::to_string(s.id) + "?action=erase";
    const auto res = client_.probe_post(path, http::Headers{});
    const auto* resp = std::get_if<http::Response>(&res);
    if (resp && resp->status >= 200 && resp->status < 300) {
      ++erased;
      ++erase_count_;
      last_erase_ = now;
      continue;
    }
    // Failures report via EvAlert{erase_failed} and NEVER touch routing
    // state (§2) — no Router involvement from this path, period.
    std::string detail =
        resp ? status_text(resp->status, resp->body)
             : std::string(client_error_name(std::get<http::Client::Error>(res)));
    err = "erase slot " + std::to_string(s.id) + ": " + detail;
    if (sink_) {
      sink_->emit(status::EvAlert{"erase_failed", util::LogLevel::Warn,
                                  "backend " + std::to_string(id_) + ": " + err});
    }
  }
  if (level_ >= util::LogLevel::Debug && erased > 0) {
    util::log(util::LogLevel::Debug, "llamacpp",
              "backend " + std::to_string(id_) + ": erased " +
                  std::to_string(erased) + " idle slot(s)");
  }
  return erased;
}

uint64_t Adapter::erase_count() const { return erase_count_; }
util::TimePoint Adapter::last_erase() const { return last_erase_; }

}  // namespace llmp::llamacpp
