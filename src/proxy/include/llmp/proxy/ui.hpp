#pragma once
#include <atomic>
#include <string_view>

#include <llmp/http/message.hpp>
#include <llmp/http/server.hpp>
#include <llmp/util/options.hpp>

namespace llmp::proxy::ui {

// Live SSE streams, counted so `--ui-max-streams` can be enforced ACROSS handler
// invocations. It is app-owned (the app outlives every worker) and referenced
// by Pipeline::Deps, exactly like the other long-lived Deps pointers.
//
// A stream is not cheap in the way a /stats poll is cheap: each one is a thread
// held open for as long as the browser tab stays open. The cap exists so the
// dashboard cannot starve the proxy of the worker pool (--ui-max-streams is
// validate()-checked to stay below --max-clients for the same reason).
class StreamSlots {
 public:
  explicit StreamSlots(int cap) : cap_(cap < 0 ? 0 : cap) {}
  bool acquire();                   // +1 when below cap; false = at cap
  void release();                   // pairs with every successful acquire
  int active() const { return live_.load(std::memory_order_relaxed); }

 private:
  const int cap_;
  std::atomic<int> live_{0};
};

// The read lane (llmp-spec §5.3): /stats and /stats/stream accept EITHER a
// configured API key OR the dashboard token, because both are read-only today.
// The two are compared the same constant-time way, and neither is ever echoed
// back. Nothing in this lane authorizes a mutation: the API key is what
// /v1/* and every future control endpoint require, and the dashboard token is
// deliberately NOT accepted there.
bool read_authorized(const http::Request&, const util::Options&);

// Serves the dashboard document (path "/ui" or "/") or one of the embedded
// assets (path "/ui/app.css", "/ui/app.js"). The document gets the dashboard
// token injected into its <meta>; the assets are byte-fixed and carry no
// secret, which is what lets them be cached while the document is not.
void serve_document(const util::Options&, http::Server::Sink&, std::string_view path);

}  // namespace llmp::proxy::ui
