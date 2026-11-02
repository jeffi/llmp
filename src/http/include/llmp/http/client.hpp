#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <variant>

#include <llmp/http/message.hpp>
#include <llmp/util/time.hpp>

namespace llmp::http {

using util::Duration;   // spec writes these unqualified (llmp-spec §5)
using util::TimePoint;

class Client {                  // one instance per backend (owns its pool)
 public:
  // NOTE(m0): Error hoisted above its first use (spec listed it last;
  // C++ requires declaration before the return types below).
  enum class Error { ConnectRefused, ConnectTimeout, ConnectDns, TlsUnsupported,
                     SendFailed, RecvEof, RecvTimeout, BadResponse, TooManyConns };
  struct Config { std::string host; uint16_t port;
                  size_t max_conns; Duration connect_timeout,
                  nonstream_read_timeout, /* REQUEST path only (§8) */
                  probe_timeout,        // ← --probe-timeout, for probe()
                  idle_reap; };
  explicit Client(Config);
  struct Head { int status; Headers headers; };
  // Non-streaming POST: full response buffered.
  std::variant<Response, Error> post(std::string_view path, const Headers&,
                                     std::span<const std::byte> body);
  // Control-plane GET (llamacpp health/models/slots/erase, llamacpp §2):
  // DEDICATED connection — bypasses the pool (no L2) — bounds the ENTIRE
  // transaction (connect + head + body) by Config::probe_timeout. GET-only
  // surface; `action=erase` POSTs ride probe_post — same dedicated-connection
  // + probe_timeout rules.
  std::variant<Response, Error> probe(std::string_view path, const Headers&);
  std::variant<Response, Error> probe_post(std::string_view path,
                                           const Headers&);
  // Streaming POST: head delivered when received; then chunk_cb per socket read
  // (raw bytes, unframed chunk-decoded). cancel_flag checked between reads.
  struct Stream { Head head; };
  std::variant<Stream, Error> post_stream(std::string_view path, const Headers&,
      std::span<const std::byte> body,
      std::function<bool(std::span<const std::byte>)> chunk_cb,
      const std::atomic<bool>& cancel_flag);
  void reap_idle(TimePoint now);
  size_t busy_conns() const;

 private:
  Config cfg_;  // M0 storage
};

}  // namespace llmp::http
