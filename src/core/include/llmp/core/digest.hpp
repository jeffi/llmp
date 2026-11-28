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

// M6d (load tier, self-tuning.md §15): translate an affinity resolve hit into
// shared-prefix BYTES for prefill-cost estimation. `depth` = number of the
// CURRENT chain's leading checkpoints shared by the hit (resolve reports the
// matching chain index + 1). Chain values live at exact multiples of the
// effective block (nested power-of-two growth, #28), so the shared length is
// depth × B_eff(len); a FULL-depth hit (the `full` checkpoint matched) is
// the entire canonical text. depth 0 ⇒ 0.
size_t hit_bytes_for(const PromptDigest& d, size_t depth, size_t prefix_block);

}  // namespace llmp::core
