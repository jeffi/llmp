#pragma once
#include <cstddef>
#include <string>
#include <vector>

#include <llmp/json/json.hpp>
#include <llmp/util/hash.hpp>

namespace llmp::core {

struct PromptDigest {               // see llmp-spec §5.2 + §6
  std::string canonical;
  util::Hash2 full;
  std::vector<util::Hash2> chain;   // checkpoints at effective-block boundaries
                                    // (prefix_block is a floor; large texts
                                    // grow it, §6.2 cost cap / decision #28)
  size_t depth() const { return chain.size(); }
};

// Builds digest from parsed request body + prefix_block size.
PromptDigest make_digest(const json::Value& body, size_t prefix_block);
std::string  session_id_for_digest(const PromptDigest&);  // "p<full.a hex>"

}  // namespace llmp::core
