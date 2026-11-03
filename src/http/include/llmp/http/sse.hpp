#pragma once
#include <cstddef>
#include <functional>
#include <span>
#include <string>  // libstdc++ does not provide std::string via <string_view>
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
  // M2 storage note (PRIVATE only — no frozen signature changed): the
  // observer is incremental, so it keeps the bytes of the not-yet-terminated
  // line plus the "data:" fields of the not-yet-dispatched event. The
  // "event:"/"id:"/"retry:" fields are parsed and discarded: the frozen
  // surface reports payloads only, so storing them would be dead state.
  std::string buf_;   // bytes after the last complete line boundary
  std::string data_;  // accumulated "data:" payload of the live event
  bool done_ = false;  // "data: [DONE]" seen
};

}  // namespace llmp::http
