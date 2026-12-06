#include <llmp/util/random.hpp>

// Every entropy syscall and every platform ifdef of this module lives HERE
// (same discipline as http/src/net.cpp, http.md §5): the header carries no
// platform detail and no caller sees a feature macro.
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) ||      \
    defined(__OpenBSD__) || defined(__DragonFly__)
#define LLMP_RANDOM_ARC4RANDOM 1
#include <stdlib.h>
#endif

#if defined(__linux__)
#define LLMP_RANDOM_GETRANDOM 1
#include <sys/random.h>
#include <unistd.h>
#endif

namespace llmp::util {
namespace {

bool seed_arc4random(std::uint8_t* dst, std::size_t n) {
#if defined(LLMP_RANDOM_ARC4RANDOM)
  arc4random_buf(dst, n);
  return true;
#else
  (void)dst;
  (void)n;
  return false;
#endif
}

bool seed_getrandom(std::uint8_t* dst, std::size_t n) {
#if defined(LLMP_RANDOM_GETRANDOM)
  std::size_t got = 0;
  while (got < n) {
    // No GRND_RANDOM: the kernel pool is already a CSPRNG and GRND_RANDOM can
    // return short without adding strength. Block (no GRND_NONBLOCK) rather
    // than report failure while the pool is still initializing.
    const ssize_t r = ::getrandom(dst + got, n - got, 0);
    if (r > 0) {
      got += static_cast<std::size_t>(r);
      continue;
    }
    if (r < 0 && errno == EINTR) continue;
    return false;  // ENOSYS / EPERM: fall through to /dev/urandom
  }
  return got == n;
#else
  (void)dst;
  (void)n;
  return false;
#endif
}

bool seed_urandom(std::uint8_t* dst, std::size_t n) {
  // Opened per call (a cold-start path only: the token is minted once at
  // startup), closed on every path by the stdio FILE* owner.
  std::FILE* f = std::fopen("/dev/urandom", "rb");
  if (f == nullptr) return false;
  const bool ok = std::fread(dst, 1, n, f) == n;
  std::fclose(f);
  return ok;
}

}  // namespace

std::string random_hex(std::size_t nbytes) {
  if (nbytes == 0) return {};
  std::vector<std::uint8_t> buf(nbytes);
  if (!seed_arc4random(buf.data(), nbytes) &&
      !seed_getrandom(buf.data(), nbytes) &&
      !seed_urandom(buf.data(), nbytes))
    return {};

  static constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  out.resize(nbytes * 2);
  for (std::size_t i = 0; i < nbytes; ++i) {
    out[2 * i] = kHex[buf[i] >> 4];
    out[2 * i + 1] = kHex[buf[i] & 0x0F];
  }
  return out;
}

}  // namespace llmp::util
