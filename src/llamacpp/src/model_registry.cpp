// ModelRegistry — union of backends' model ids for /v1/models aggregation
// (llamacpp.md §2, llmp-spec C15). Insertion-ordered first-seen dedup; a
// backend's update REPLACES its reported set, so an id survives until its
// last reporter drops it (refresh failures never call update → the previous
// document stands, llamacpp §3).
#include <llmp/llamacpp/adapter.hpp>

#include <algorithm>
#include <chrono>
#include <string>
#include <utility>

namespace llmp::llamacpp {

void ModelRegistry::update(BackendId id, std::vector<std::string> model_ids) {
  if (start_epoch_ == 0) {
    start_epoch_ = static_cast<int64_t>(
        std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());
  }
  // Drop this backend from ids it no longer reports; an id leaves the union
  // only when its LAST reporter drops it.
  for (auto it = owners_.begin(); it != owners_.end();) {
    it->second.erase(id);
    if (it->second.empty()) {
      order_.erase(std::remove(order_.begin(), order_.end(), it->first),
                   order_.end());
      it = owners_.erase(it);
    } else {
      ++it;
    }
  }
  // Add the current set; first reporter of an id appends it to the order
  // ("first-seen backend wins", §2).
  for (const std::string& m : model_ids) {
    std::set<BackendId>& owners = owners_[m];
    if (owners.empty()) order_.push_back(m);
    owners.insert(id);
  }
}

json::Value ModelRegistry::oai_models_document() const {
  // Static-shaped OpenAI document (§3): created = llmp start epoch,
  // owned_by = "llmp". The frozen json API has no array-append (json.md §1),
  // so the document is composed via dump→concat→parse — the same lossless
  // round-trip as mockllama's json_array / status/view.cpp.
  std::string text = "{\"object\":\"list\",\"data\":[";
  for (size_t i = 0; i < order_.size(); ++i) {
    json::Value e = json::Value::object();
    e["id"] = json::Value(order_[i]);
    e["object"] = json::Value(std::string("model"));
    e["created"] = json::Value(start_epoch_);
    e["owned_by"] = json::Value(std::string("llmp"));
    if (i != 0) text += ',';
    text += json::dump(e);
  }
  text += "]}";
  const auto parsed = json::parse(text);
  if (const auto* v = std::get_if<json::Value>(&parsed)) return *v;
  return json::Value::object();  // unreachable: the composed text is valid
}

}  // namespace llmp::llamacpp
