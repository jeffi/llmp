#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string>

#include <llmp/http/message.hpp>
#include <llmp/util/time.hpp>

namespace llmp::http {

using util::Duration;  // spec writes Duration unqualified (llmp-spec §5)

class Server {
 public:
  // Sink streams a response incrementally on the worker thread.
  // Framing rule (llmp-spec §8 invariant): if the handler's head carries
  // Content-Length, write_chunk writes raw body bytes with NO chunked framing
  // (and finish() validates bytes-sent == CL). If it does not, Sink applies
  // Transfer-Encoding: chunked itself. HTTP/1.0 request peers always get
  // CL-or-close (no chunked). For HEAD requests, write_chunk body bytes are
  // discarded (head only, per RFC).
  class Sink {
   public:
    void write_head(int status, const Headers&);
    void write_chunk(std::span<const std::byte>);  // flushes; false → client gone
    void finish();                                  // end chunked stream / close
    bool client_gone() const;                       // sticky after first write failure
    bool probe_hangup() const;                      // non-blocking poll() of the
  };                                                // client fd (POLLHUP|POLLERR);
                                                    // safe from the worker between
                                                    // writes — feeds queued-wait
                                                    // CancelFn (llmp-spec §7.2)
  using Handler = std::function<void(Request&&, Sink&)>;

  bool listen(std::string_view host, uint16_t port, std::string& err);
  uint16_t port() const;                    // resolved (supports port 0 for tests)
  void serve(const Handler&);               // accept loop on calling thread
  void stop();                              // safe from any thread; wakes accept
  void set_limits(size_t max_header_bytes, size_t max_body_bytes, int max_conns,
                  Duration idle_timeout);   // per llmp-spec §8
  int active_conns() const;                 // worker threads serving requests
                                            // (pulled by StatusModel gauges)
};

}  // namespace llmp::http
