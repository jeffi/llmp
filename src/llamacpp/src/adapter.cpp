// llamacpp Adapter — everything llama.cpp-specific on the control plane
// (llamacpp.md §1–§3). Every call rides http::Client::probe / probe_post:
// DEDICATED (non-pooled) connections with the ENTIRE transaction bounded by
// Config::probe_timeout; nothing here touches the keep-alive pool or the
// 600 s non-stream REQUEST read timeout (llmp-spec §8). No threads, no
// util::now() — `now` is injected everywhere the spec pins time (probe
// debounce, erase gauges); probe_health's `now` flows straight into
// Router::on_health.
#include <llmp/llamacpp/adapter.hpp>

#include <cctype>
#include <chrono>
#include <cmath>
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

// Whitespace is what HTML is mostly MADE of: a collapsed run is one space, and
// a note has to fit on a line.
std::string collapse_ws(const std::string& in) {
  std::string out;
  bool pending_space = false;
  for (const char c : in) {
    if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v') {
      pending_space = !out.empty();
      continue;
    }
    if (pending_space) out.push_back(' ');
    pending_space = false;
    out.push_back(c);
  }
  return out;
}

std::string strip_tags(const std::string& in) {
  std::string out;
  bool in_tag = false;
  for (const char c : in) {
    if (c == '<') in_tag = true;
    else if (c == '>') in_tag = false;
    else if (!in_tag) out.push_back(c);
  }
  return out;
}

// A body that is a WEB PAGE is not a message. An Express-style 404 arrives as
// a whole HTML document — `<!DOCTYPE html>…<title>Error</title>…<pre>Cannot
// GET /metrics</pre>…` — and this text is what the operator sees on one line
// of the dashboard and in every /stats consumer. So HTML is reduced to the
// line it is hiding: prefer the first <pre> (where these servers put the
// actual sentence), else the tag-stripped document, with whitespace collapsed.
// Only the head of the body is examined: a proxy's error page is informative
// at the top and the note is capped anyway.
std::string html_snippet(const std::string& text) {
  constexpr size_t kHead = 4096;
  const std::string head = text.size() > kHead ? text.substr(0, kHead) : text;
  std::string lower;
  lower.reserve(head.size());
  for (const char c : head)
    lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  const size_t pre = lower.find("<pre");
  if (pre != std::string::npos) {
    const size_t gt = lower.find('>', pre);
    const size_t close = gt == std::string::npos ? std::string::npos
                                                 : lower.find("</pre", gt);
    if (gt != std::string::npos && close != std::string::npos && close > gt)
      return collapse_ws(strip_tags(head.substr(gt + 1, close - gt - 1)));
  }
  return collapse_ws(strip_tags(head));
}

bool looks_like_html(const std::string& text) {
  for (const char c : text) {
    if (c == ' ' || c == '\t' || c == '\n' || c == '\r') continue;
    return c == '<';
  }
  return false;
}

// Body snippet for error strings: prefer {"error":{"message":...}} (llama.cpp
// shape, llamacpp §1), then a web page's own sentence, else the raw body;
// capped so a wedged proxy can never blow up a log line.
std::string body_snippet(const llmp::http::Bytes& body) {
  std::string text = bytes_to_string(body);
  const auto parsed = json::parse(text);
  if (const auto* v = std::get_if<json::Value>(&parsed); v && v->is_object()) {
    const json::Value& err = v->at("error");
    if (err.is_object() && err.at("message").is_string()) {
      text = std::string(err.at("message").as_string());
    }
  } else if (looks_like_html(text)) {
    text = html_snippet(text);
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

// ---- the idle rate probe's route ladder (v0.5.2, llmp-spec §7.1) ----------
//
// The probe is the ONE request llmp writes itself: a proxied request's path is
// the CLIENT's, relayed verbatim (§8's prefix-join is identity in v1), so
// nowhere in llmp does "the route this backend generates on" exist as a fact
// until asked. llama.cpp's route table is not one table either — stock answers
// the legacy /completion, and a rewritten wrapper in the field answers
// /v1/chat/completions and NOTHING else (its /completion and /v1/completions
// are 404, measured on the live fleet, v0.5.1's first day). So the route is
// discovered, and ordered by what the ASK costs:
//   /completion            raw prompt, no template, no conversation, no slot
//   /v1/completions        the same ask on the modern surface
//   /v1/chat/completions   the route real traffic already proved answers — at
//                          the price of a templated prefill and one synthetic
//                          conversation parked in a slot until it is evicted
struct ProbeRoute {
  enum Shape { kLegacy, kOpenAiCompletion, kOpenAiChat };
  const char* path;
  Shape shape;
};
constexpr ProbeRoute kProbeRoutes[] = {
    {"/completion", ProbeRoute::kLegacy},
    {"/v1/completions", ProbeRoute::kOpenAiCompletion},
    {"/v1/chat/completions", ProbeRoute::kOpenAiChat},
};
constexpr int kProbeRouteCount =
    static_cast<int>(sizeof(kProbeRoutes) / sizeof(kProbeRoutes[0]));

// "There is no such ROUTE here" — the ONLY answer that advances the ladder.
// 404 is stock llama.cpp and every wrapper; 405 says the path is known and the
// method is not (a GET-only surface: still nothing to ask); 501 is what
// llama.cpp answers for a surface it was not built with. A 400 or 500 is a
// route that EXISTS and refused, which is a different fact and stops the walk.
bool is_missing_route(int status) {
  return status == 404 || status == 405 || status == 501;
}

// The frozen json::Value API has no array-append (json.md §1) — established
// doctrine (status/view.cpp, perf/perf.cpp, mockllama): compose via
// dump→concat→parse.
json::Value array_of(const std::vector<json::Value>& elems) {
  std::string text = "[";
  for (size_t i = 0; i < elems.size(); ++i) {
    if (i != 0) text += ',';
    text += json::dump(elems[i]);
  }
  text += ']';
  auto parsed = json::parse(text);
  if (auto* v = std::get_if<json::Value>(&parsed)) return std::move(*v);
  return json::Value::array();  // unreachable: dumps of Values always parse
}

// The probe's body, in the dialect the route speaks. A fixed two-word prompt:
// its prefill is noise against the decode window, and the probe never cares
// about the CONTENT of the answer (a rate is a rate).
//
// The token cap's KEY differs per surface — legacy llama.cpp says n_predict,
// the OpenAI shapes say max_tokens — and it is a CAP, not a demand: a chat
// decode that meets EOS stops early. That is why the parse takes the token
// count from the box's own accounting rather than from this number.
//
// No `model` field on any dialect: llama.cpp defaults to the loaded model and
// REJECTS a name it does not recognize, so a guessed alias would fail for a
// reason that has nothing to do with whether the route exists.
std::string probe_body(ProbeRoute::Shape shape, int tokens) {
  json::Value body = json::Value::object();
  const std::string text("rate probe tokens");
  const json::Value cap{static_cast<int64_t>(tokens)};
  if (shape == ProbeRoute::kOpenAiChat) {
    json::Value msg = json::Value::object();
    msg["role"] = json::Value(std::string("user"));
    msg["content"] = json::Value(text);
    body["messages"] = array_of({msg});
    body["max_tokens"] = cap;
  } else {
    body["prompt"] = json::Value(text);
    body[shape == ProbeRoute::kLegacy ? "n_predict" : "max_tokens"] = cap;
  }
  body["stream"] = json::Value(false);
  return json::dump(body);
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

Adapter::PropsRead Adapter::read_props(Props& out, std::string& err) {
  // A server that has already answered 404/501 is not asked again (same
  // discipline as the /slots 501 latch): the answer is a fact about the
  // backend, not about right now.
  if (props_unsupported()) {
    err = "props endpoint absent (HTTP 404)";
    return PropsRead::Unsupported;
  }
  err.clear();
  const auto res = client_.probe("/props", http::Headers{});
  const auto* resp = std::get_if<http::Response>(&res);
  if (!resp) {
    err = client_error_name(std::get<http::Client::Error>(res));
    return PropsRead::Failed;
  }
  // 404: stock llama.cpp has no /props at all. 501: a server that knows the
  // route and refuses it. Both mean "this backend will never answer this
  // question" — latch, and let the panel say so.
  if (resp->status == 404 || resp->status == 501) {
    err = status_text(resp->status, resp->body);
    note_props_unsupported();
    return PropsRead::Unsupported;
  }
  if (resp->status != 200) {
    err = status_text(resp->status, resp->body);
    return PropsRead::Failed;
  }
  const auto parsed = json::parse(bytes_to_string(resp->body));
  const json::Value* root = std::get_if<json::Value>(&parsed);
  if (!root || !root->is_object()) {
    err = "malformed /props payload (not an object)";
    return PropsRead::Failed;
  }
  // Tolerant by doctrine: /props has no llama.cpp-standard shape (measured
  // 2026-12-08 — the live fleet answers it from a rewritten wrapper). Every
  // field is read ONLY when present and of the right kind; an absent field
  // keeps its sentinel, so the panel prints "not reported" instead of a
  // number the backend never gave. `chat_template` (94% of the measured body)
  // is deliberately not looked at: parsing keeps no reference into the
  // document, so what is never copied out costs nothing to receive once.
  const json::Value& v = *root;
  if (v.has("build_info") && v.at("build_info").is_string())
    out.build_info = std::string(v.at("build_info").as_string());
  if (v.has("model_alias") && v.at("model_alias").is_string())
    out.model_alias = std::string(v.at("model_alias").as_string());
  if (v.has("total_slots") && v.at("total_slots").is_number())
    out.total_slots = v.at("total_slots").as_int();
  // The context capacity lives one level down in the measured shape; reading
  // the top-level `n_ctx` too costs one branch and covers a server that
  // spells it flat (stock llama.cpp does).
  const json::Value& gen = v.at("default_generation_settings");
  if (gen.is_object() && gen.has("n_ctx") && gen.at("n_ctx").is_number())
    out.n_ctx = gen.at("n_ctx").as_int();
  else if (v.has("n_ctx") && v.at("n_ctx").is_number())
    out.n_ctx = v.at("n_ctx").as_int();
  const json::Value& mod = v.at("modalities");
  if (mod.is_object() && mod.has("vision"))
    out.vision = mod.at("vision").as_bool(false);
  if (v.has("is_sleeping")) out.sleeping = v.at("is_sleeping").as_bool(false);
  if (!out.present()) {
    // 200 with an object that carries none of the fields we read: nothing to
    // render. Not Unsupported (the endpoint exists and answered) and not a
    // keep-the-last-good Failed — an Ok whose Props says nothing, which the
    // panel renders as "backend said nothing".
    err = "props carried no known fields";
  }
  return PropsRead::Ok;
}

Adapter::MetricsRead Adapter::read_metrics(BeMetrics& out, std::string& err) {
  // A backend that answered "I do not speak JSON metrics" once will not
  // change its answer between polls (one fetch EVER — the slot/props latch
  // discipline; here the fleet's cost model makes it more than tidiness: an
  // unlatched retry is a fresh stdlib connection per interval, forever).
  if (metrics_unsupported()) {
    err = "metrics endpoint is not a JSON document";
    return MetricsRead::Unsupported;
  }
  err.clear();
  const auto res = client_.probe("/metrics", http::Headers{});
  const auto* resp = std::get_if<http::Response>(&res);
  if (!resp) {
    err = client_error_name(std::get<http::Client::Error>(res));
    return MetricsRead::Failed;
  }
  if (resp->status == 404 || resp->status == 501) {
    err = status_text(resp->status, resp->body);
    note_metrics_unsupported();
    return MetricsRead::Unsupported;
  }
  if (resp->status != 200) {
    err = status_text(resp->status, resp->body);
    return MetricsRead::Failed;
  }
  const auto parsed = json::parse(bytes_to_string(resp->body));
  const json::Value* root = std::get_if<json::Value>(&parsed);
  if (!root || !root->is_object()) {
    // The third "will never answer" witness: a stock llama.cpp built
    // --metrics answers this route in PROMETHEUS TEXT. Two independent
    // tells (declared text/*, or a '#' comment line — the format's own
    // first char) latch; plain garbage under a JSON content-type does not,
    // because garbage describes the last response and not the backend.
    const bool declared_text =
        resp->headers.get("Content-Type")
            .value_or(std::string_view{})
            .starts_with("text/");
    std::string_view body(reinterpret_cast<const char*>(resp->body.data()),
                          resp->body.size());
    const size_t first = body.find_first_not_of(" \t\r\n");
    const bool prometheus = first != std::string_view::npos && body[first] == '#';
    if (declared_text || prometheus) {
      err = "metrics endpoint answers Prometheus text, not JSON";
      note_metrics_unsupported();
      return MetricsRead::Unsupported;
    }
    err = "malformed /metrics payload (not an object)";
    return MetricsRead::Failed;
  }
  // The kept ~1.8 KB of a measured ~15 KB body (metrics.hpp states each
  // field's claim and the case for dropping the rest). Tolerant per field:
  // Strata sends nulls for the live per-request fields while idle, and a
  // null is exactly "not said" here — the same -1/"" sentinel a missing
  // field gets, never a fabricated 0 or "idle".
  const json::Value& v = *root;
  const auto grab_i = [](const json::Value& obj, std::string_view key,
                         int64_t& dst) {
    if (obj.has(key) && obj.at(key).is_number()) dst = obj.at(key).as_int();
  };
  const auto grab_d = [](const json::Value& obj, std::string_view key,
                         double& dst) {
    if (obj.has(key) && obj.at(key).is_number()) dst = obj.at(key).as_double();
  };
  const json::Value& live = v.at("live");
  if (live.is_object()) {
    if (live.has("state") && live.at("state").is_string())
      out.live_state = std::string(live.at("state").as_string());
    grab_i(live, "queued", out.live_queued);
    grab_i(live, "running", out.live_running);
    grab_i(live, "waiting", out.live_waiting);
    grab_i(live, "admitting", out.live_admitting);
    grab_i(live, "outside_slots", out.live_outside_slots);
    grab_d(live, "tok_s", out.live_tok_s);
    // live.slots[] is NOT read: the same blind "idle" word /slots was
    // measured giving mid-decode (docs findings 2026-12-08, third sighting),
    // and a per-slot heatmap drawn from it would launder that into a
    // picture. llmp reads the backend's state, never invents a slot's.
  }
  const json::Value& totals = v.at("totals");
  if (totals.is_object()) {
    grab_i(totals, "requests", out.requests);
    grab_i(totals, "prompt_tokens", out.prompt_tokens);
    grab_i(totals, "reused", out.reused);
    grab_i(totals, "output_tokens", out.output_tokens);
    grab_d(totals, "prompt_ms", out.prompt_ms);
    grab_d(totals, "decode_ms", out.decode_ms);
  }
  const json::Value& conv = v.at("conversation_cache");
  if (conv.is_object()) {
    grab_i(conv, "requests_reused", out.conv_requests_reused);
    grab_i(conv, "reused_tokens", out.conv_reused_tokens);
    grab_i(conv, "parks", out.conv_parks);
    grab_i(conv, "restores", out.conv_restores);
    grab_i(conv, "evictions", out.conv_evictions);
    grab_i(conv, "bytes", out.conv_bytes);
    grab_i(conv, "budget_mib", out.conv_budget_mib);
  }
  // requests[] / history / hardware / live.slots[] / phase / per-request
  // live fields: never even copied, which is the whole point of parsing
  // instead of proxying — 73% of the body churns per poll, so the wire pays
  // but nothing above this function does.
  if (!out.present()) err = "metrics carried no known fields";
  return MetricsRead::Ok;
}

bool Adapter::probe_decode(int tokens, util::TimePoint started,
                           util::TimePoint ended, ProbeResult& out,
                           std::string& err) {
  // §7.1 (decision #39): one synthetic solo decode, control-plane doctrine
  // end to end — dedicated connection, the WHOLE transaction bounded by
  // --probe-timeout inside probe_post, no pool, no Pipeline, no clock read.
  const double wall = std::chrono::duration<double>(ended - started).count();
  out = ProbeResult{};
  out.wall_s = wall > 0.0 ? wall : 0.0;
  if (tokens < 1) { err = "probe needs at least one token"; return false; }
  if (probe_unsupported()) {
    // Already answered for, once. Not even counted as an ask: nothing reaches
    // the wire, and `probing.requests` that grows every --probe-interval for a
    // permanent answer is a ledger lying about work that did not happen. The
    // CALLER gates on probe_unsupported() too — this is the belt to those
    // braces, for a caller that forgot.
    err = "no probeable route on this backend";
    return false;
  }
  probe_requests_.fetch_add(1, std::memory_order_relaxed);  // ledger: ONE ask,
  // however many routes the ladder walks to answer it (adapter.hpp §5.3).
  // The latched route first (it ANSWERED once, so it is the cheapest guess),
  // then the table in cost order. A latch that has gone stale — a backend
  // restarted under llmp with a different build — is re-found by the same walk
  // and re-latched, so a wrong latch costs one slow probe, never a wrong belief.
  int order[kProbeRouteCount];
  const int latched = probe_route_.load(std::memory_order_relaxed);
  order[0] = (latched >= 0 && latched < kProbeRouteCount) ? latched : 0;
  int n = 1;
  for (int i = 0; i < kProbeRouteCount; ++i)
    if (i != order[0]) order[n++] = i;

  std::string refused;  // the "no such route" answers, for the latch's err
  for (int step = 0; step < n; ++step) {
    const ProbeRoute& r = kProbeRoutes[order[step]];
    const std::string text = probe_body(r.shape, tokens);
    const std::byte* bytes = reinterpret_cast<const std::byte*>(text.data());  // NOLINT
    http::Headers h;
    h.add("Content-Type", "application/json");
    const auto res = client_.probe_post(r.path, h, {bytes, text.size()});
    const auto* resp = std::get_if<http::Response>(&res);
    if (resp == nullptr) {
      // No answer at all. The ladder walks ROUTES, not health: a wedged backend
      // costs ONE --probe-timeout tick here, not one per candidate surface —
      // §8's probe doctrine is per-probe precisely so a stalled box cannot
      // multiply its cost.
      err = client_error_name(std::get<http::Client::Error>(res));
      return false;
    }
    if (is_missing_route(resp->status)) {
      if (!refused.empty()) refused += ", ";
      refused += r.path;
      refused += " " + std::to_string(resp->status);
      continue;  // this build has no such surface: ask in the next dialect
    }
    if (resp->status < 200 || resp->status >= 300) {
      // The route EXISTS and said no — a 400 about the body, a 500 about its
      // day. Asking two more dialects would trade a true failure for a
      // different route's answer, and no latch follows from a temporary no.
      err = status_text(resp->status, resp->body) + " on " + r.path;
      return false;
    }
    // This route answers. Latch it before reading the numbers: "where to ask"
    // is true even when this particular reply carries no usable accounting.
    probe_route_.store(order[step], std::memory_order_relaxed);
    if (level_ >= util::LogLevel::Debug && order[step] != latched) {
      util::log(util::LogLevel::Debug, "llamacpp",
                "backend " + std::to_string(id_) + ": rate probe latched on " +
                    r.path +
                    (refused.empty() ? std::string() : " (no " + refused + ")"));
    }
    const auto parsed = json::parse(bytes_to_string(resp->body));
    const auto* v = std::get_if<json::Value>(&parsed);
    int64_t reported = 0;  // what the box says it DECODED (0 = it did not say)
    if (v != nullptr && v->is_object()) {
      const json::Value& u = v->at("usage");
      if (u.is_object()) reported = u.at("completion_tokens").as_int(0);
      // The legacy /completion answers "timing"; every modern shape says
      // "timings". Either is the box's OWN decode accounting — preferred over
      // wall, which also prices connect + prompt prefill.
      const json::Value& t = v->at("timings").is_object() ? v->at("timings")
                                                          : v->at("timing");
      if (t.is_object()) {
        const double pn = t.at("predicted_n").as_double(0.0);
        const double pm = t.at("predicted_ms").as_double(0.0);
        if (pn > 0.0 && pm > 0.0 && std::isfinite(pn) && std::isfinite(pm)) {
          out.tokens = static_cast<int64_t>(pn);
          out.tps = pn / (pm / 1000.0);
          return out.tps > 0.0 && std::isfinite(out.tps);
        }
      }
    }
    // No usable timing: wall fallback over the caller's window. Honest about
    // what it measures (connect + prefill + decode), and priced by the tokens
    // the box REPORTS — on the chat route the ask is a CAP, so assuming the
    // full `tokens` for a decode that met EOS early would overstate the rate by
    // exactly the tokens that were never generated.
    const int64_t decoded = reported > 0 ? reported : tokens;
    if (wall > 0.0 && std::isfinite(wall)) {
      out.tokens = decoded;
      out.tps = static_cast<double>(decoded) / wall;
      return true;
    }
    err = "probe answered without timings and the wall window is degenerate";
    return false;
  }
  // Every candidate answered "there is no such route": this build has no
  // generation surface llmp can ask, which is a fact about the BACKEND and so
  // latches — the /props and /metrics discipline. Without the latch the
  // measured tier re-asks a permanent question every --probe-interval forever;
  // with it the fleet says why ONCE (the event this return feeds) and the
  // belief forms from real traffic instead.
  probe_unsupported_.store(true, std::memory_order_relaxed);
  err = "no probeable route: " + refused;
  return false;
}

}  // namespace llmp::llamacpp
