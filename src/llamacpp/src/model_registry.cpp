#include <llmp/llamacpp/adapter.hpp>

#include <stdexcept>
#include <utility>

namespace llmp::llamacpp {

void ModelRegistry::update(BackendId /*id*/, std::vector<std::string> /*model_ids*/) {
  throw std::logic_error("unimplemented: llmp::llamacpp::ModelRegistry::update");
}
json::Value ModelRegistry::oai_models_document() const {
  return {};  // M0 safe default: Null (real impl renders §5.5 OpenAI doc)
}

}  // namespace llmp::llamacpp
