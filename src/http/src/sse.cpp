// SSE *observation* parser (http.md §2 <llmp/http/sse.hpp>). This never gates
// forwarding: the relay copies raw bytes on its own path (llmp-spec §8), and
// this file only reads the byte stream to notice event boundaries.
#include <llmp/http/sse.hpp>

#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "internal.hpp"

namespace llmp::http {
namespace {

// Field grammar per the HTML Living Standard §9.2.5 ("event stream"): line
// terminators CRLF / CR / LF, ':' starts a comment, one leading space of a
// field value is stripped, unknown fields are ignored.
constexpr std::size_t kMaxPendingBytes = 8U << 20;  // defensive give-up cap

}  // namespace

void SseObserver::feed(std::span<const std::byte> bytes) {
  buf_.append(detail::view_of(bytes));
  std::size_t pos = 0;
  while (pos < buf_.size()) {
    std::size_t idx = std::string::npos;
    for (std::size_t i = pos; i < buf_.size(); ++i) {
      const char c = buf_[i];
      if (c == '\r' || c == '\n') {
        idx = i;
        break;
      }
    }
    if (idx == std::string::npos) break;  // no complete line yet
    const std::string line = buf_.substr(pos, idx - pos);
    std::size_t next = idx + 1;
    if (buf_[idx] == '\r') {
      // CR and CRLF are both one terminator: a CR at the very end of the
      // buffer is ambiguous, so wait for the next feed() to decide.
      if (next == buf_.size()) break;
      if (buf_[next] == '\n') ++next;
    }
    pos = next;
    if (line.empty()) {  // blank line = event boundary
      if (!data_.empty()) {
        if (data_.back() == '\n') data_.pop_back();  // SSE drops the last LF
        if (data_ == "[DONE]") done_ = true;
        if (cb_) cb_(std::string_view(data_));
      }
      data_.clear();
      continue;
    }
    if (line[0] == ':') continue;  // comment (llama.cpp "--sse-ping-interval")
    const std::size_t colon = line.find(':');
    std::string_view field = line;
    std::string_view value;
    if (colon != std::string::npos) {
      field = std::string_view(line).substr(0, colon);
      value = std::string_view(line).substr(colon + 1);
      if (!value.empty() && value[0] == ' ') value.remove_prefix(1);
    }
    if (field == "data") {
      data_.append(value.data(), value.size());
      data_.push_back('\n');
    }
    // "event:", "id:" and "retry:" are parsed and discarded (the frozen
    // surface reports payloads only — storing them would be dead state), and
    // unknown fields are ignored, per spec.
  }
  buf_.erase(0, pos);
  if (buf_.size() > kMaxPendingBytes) {  // pathological unterminated stream
    buf_.clear();
    data_.clear();
  }
}

void SseObserver::on_event(EventCb cb) { cb_ = std::move(cb); }

bool SseObserver::done_seen() const { return done_; }

}  // namespace llmp::http
