#pragma once
#include <cstddef>
#include <string>

namespace llmp::util {

// CSPRNG-seeded bytes rendered as lowercase hex (nbytes -> 2n chars).
//
// Only for non-deterministic runtime identity (the dashboard's session token):
// determinism is a contract EVERYWHERE else (llmp-spec §5 "no wall clock in
// decisions"), so this is deliberately the single random source in the tree
// and nothing in core/ may reach for it.
//
// Sources, in order: arc4random_buf (Apple/BSD), getrandom (Linux), then
// /dev/urandom — each a blocking-until-seeded kernel source, never
// std::random_device (its quality is implementation-defined and it may throw).
// Returns "" ONLY when every source failed; callers must treat that as a fatal
// configuration error rather than degrading to a guessable value.
std::string random_hex(std::size_t nbytes);

}  // namespace llmp::util
