#pragma once
#include <cstddef>
#include <functional>
#include <span>
#include <string_view>
#include <utility>

namespace llmp::http {

class SseObserver {             // fed raw (post-chunk-decode) bytes
 public:
  void feed(std::span<const std::byte>);   // scans event boundaries; calls callbacks
  using EventCb = std::function<void(std::string_view event_data)>;
  void on_event(EventCb);                   // per completed "data:" event payload
  bool done_seen() const;                   // data: [DONE]
  // NOTE: relay copies raw bytes independently; this never gates forwarding.

 private:
  EventCb cb_;  // M0 storage
};

}  // namespace llmp::http
