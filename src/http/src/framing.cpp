// Pure HTTP/1.1 byte codec — the shared seam of 00-infra §1.1. NO sockets, NO
// timers, NO allocation policy, and deliberately no dependency on anything but
// the standard library and <llmp/http/framing.hpp> types: the future poll/v2
// build reuses this file verbatim (component-doctrine #5, #7 tier T1), so it
// must not grow module-private or variant-owned dependencies.
#include <llmp/http/framing.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace llmp::http {
namespace {

constexpr std::string_view kCrlf = "\r\n";

// A chunk size line (or trailer line) longer than this is hostile input, not
// HTTP: reject rather than grow without bound.
constexpr std::size_t kMaxFramingLineBytes = 4096;

// Single chunk larger than 1 TiB is rejected as Malformed (llmp bodies are
// capped by --max-body-bytes long before this).
constexpr std::uint64_t kMaxChunkSize = 1ULL << 40;

bool hex_digit(char c, unsigned& out) {
  if (c >= '0' && c <= '9') {
    out = static_cast<unsigned>(c - '0');
    return true;
  }
  if (c >= 'a' && c <= 'f') {
    out = static_cast<unsigned>(c - 'a') + 10U;
    return true;
  }
  if (c >= 'A' && c <= 'F') {
    out = static_cast<unsigned>(c - 'A') + 10U;
    return true;
  }
  return false;
}

// RFC 9110 §5.6.2 tchar.
bool is_tchar(char c) {
  if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))
    return true;
  constexpr std::string_view specials = "!#$%&'*+-.^_`|~";
  return specials.find(c) != std::string_view::npos;
}

bool is_ows(char c) { return c == ' ' || c == '\t'; }

std::string_view trim_ows(std::string_view v) {
  std::size_t b = 0;
  std::size_t e = v.size();
  while (b < e && is_ows(v[b])) ++b;
  while (e > b && is_ows(v[e - 1])) --e;
  return v.substr(b, e - b);
}

// Field values are VCHAR/obs-text plus HTAB (RFC 9112 §3.2.4): control chars
// other than HTAB, and NUL, are rejected.
bool value_chars_ok(std::string_view v) {
  for (const char c : v) {
    const unsigned char u = static_cast<unsigned char>(c);
    if (u == 0U || u == 0x7fU) return false;
    if (u < 0x20U && c != '\t') return false;
  }
  return true;
}

bool method_of(std::string_view name, Method& out) {
  if (name == "GET") out = Method::Get;
  else if (name == "POST") out = Method::Post;
  else if (name == "HEAD") out = Method::Head;
  else if (name == "OPTIONS") out = Method::Options;
  else if (name == "DELETE") out = Method::Delete;
  else return false;  // PUT/PATCH/TRACE/… are outside the frozen Method set
  return true;
}

// "5;ext=1\r\n" → 5. Strict: CRLF-terminated, ≥1 hex digit, no leading OWS,
// extensions parsed-and-ignored (http.md §2).
bool parse_chunk_size_line(const std::string& line, std::uint64_t& size) {
  if (line.size() < 3 || line[line.size() - 2] != '\r' || line.back() != '\n')
    return false;
  const std::string_view body(line.data(), line.size() - 2);
  const std::size_t semi = body.find(';');
  const std::string_view hex_part =
      semi == std::string_view::npos ? body : body.substr(0, semi);
  if (hex_part.empty() || hex_part.size() > 16) return false;
  std::uint64_t v = 0;
  for (const char c : hex_part) {
    unsigned d = 0;
    if (!hex_digit(c, d)) return false;
    v = v * 16U + d;
  }
  if (v > kMaxChunkSize) return false;
  size = v;
  return true;
}

bool parse_one_header_line(
    std::string_view line,
    std::vector<std::pair<std::string, std::string>>& out) {
  if (line.empty()) return false;  // blank line inside a block
  // obs-fold continuation lines are rejected outright (http.md §2: "obs-fold
  // rejected"): RFC 9112 §5.2 lets a recipient reject them, and llmp's only
  // producers are llama.cpp + llmp itself.
  if (line[0] == ' ' || line[0] == '\t') return false;
  const std::size_t colon = line.find(':');
  if (colon == std::string_view::npos || colon == 0) return false;
  const std::string_view name = line.substr(0, colon);
  for (const char c : name)
    if (!is_tchar(c)) return false;
  const std::string_view value = line.substr(colon + 1);
  if (!value_chars_ok(value)) return false;
  out.emplace_back(std::string(name), std::string(trim_ows(value)));
  return true;
}

}  // namespace

std::optional<RequestLine> parse_request_line(std::string_view line) {
  if (line.ends_with('\r')) line.remove_suffix(1);
  const std::size_t sp1 = line.find(' ');
  if (sp1 == std::string_view::npos) return std::nullopt;
  const std::size_t sp2 = line.find(' ', sp1 + 1);
  if (sp2 == std::string_view::npos) return std::nullopt;
  const std::string_view target = line.substr(sp1 + 1, sp2 - sp1 - 1);
  const std::string_view version = line.substr(sp2 + 1);
  if (version.find(' ') != std::string_view::npos) return std::nullopt;  // junk
  if (version != "HTTP/1.0" && version != "HTTP/1.1") return std::nullopt;
  Method method = Method::Get;
  if (!method_of(line.substr(0, sp1), method)) return std::nullopt;
  if (target.empty()) return std::nullopt;
  for (const char c : target) {  // no controls/whitespace inside the target
    const unsigned char u = static_cast<unsigned char>(c);
    if (u <= 0x20U || u == 0x7fU) return std::nullopt;
  }
  return RequestLine{method, std::string(target), std::string(version)};
}

std::optional<std::pair<int, std::string>> parse_status_line(std::string_view line) {
  if (line.ends_with('\r')) line.remove_suffix(1);
  constexpr std::string_view prefix = "HTTP/1.";
  if (line.size() < prefix.size() + 4) return std::nullopt;
  if (line.substr(0, prefix.size()) != prefix) return std::nullopt;
  const char minor = line[prefix.size()];
  if (minor != '0' && minor != '1') return std::nullopt;
  if (line.size() == prefix.size() + 1) {  // "HTTP/1.1" with no status at all
    return std::nullopt;
  }
  if (line[prefix.size() + 1] != ' ') return std::nullopt;
  const std::string_view rest = line.substr(prefix.size() + 2);
  if (rest.size() < 3) return std::nullopt;
  for (std::size_t i = 0; i < 3; ++i)
    if (rest[i] < '0' || rest[i] > '9') return std::nullopt;
  int status = 0;
  for (std::size_t i = 0; i < 3; ++i)
    status = status * 10 + static_cast<int>(rest[i] - '0');
  std::string_view reason = rest.substr(3);
  if (!reason.empty()) {
    if (reason[0] != ' ') return std::nullopt;  // "200x" is not a status line
    reason.remove_prefix(1);                    // reason-phrase may be empty
  }
  return std::make_pair(status, std::string(reason));
}

std::optional<std::vector<std::pair<std::string, std::string>>> parse_header_block(
    std::string_view block) {
  std::vector<std::pair<std::string, std::string>> out;
  // CRLF discipline first: a bare LF is not a line ending in this protocol
  // stack (http.md §2 "CRLF-pairs").
  for (std::size_t i = 0; i < block.size(); ++i)
    if (block[i] == '\n' && (i == 0 || block[i - 1] != '\r')) return std::nullopt;
  if (block.empty()) return out;  // a head with no header fields is legal
  if (block.back() == '\n') block.remove_suffix(2);  // the final line's CRLF
  if (block.empty()) return out;
  std::size_t pos = 0;
  for (;;) {
    const std::size_t end = block.find(kCrlf, pos);
    const std::string_view line = end == std::string_view::npos
                                      ? block.substr(pos)
                                      : block.substr(pos, end - pos);
    if (!parse_one_header_line(line, out)) return std::nullopt;
    if (end == std::string_view::npos) break;
    pos = end + 2;
    if (pos == block.size()) break;  // trailing CRLF already consumed above
  }
  return out;
}

std::string serialize_request_line(Method m, std::string_view target) {
  std::string out(to_string(m));
  out.push_back(' ');
  out.append(target.data(), target.size());
  out.append(" HTTP/1.1\r\n");
  return out;
}

std::string serialize_status_line(int status, std::string_view reason) {
  std::string out = "HTTP/1.1 ";
  const std::string code = std::to_string(status);
  out.append(code.data(), code.size());
  if (!reason.empty()) {  // no dangling space when there is no reason phrase
    out.push_back(' ');
    out.append(reason.data(), reason.size());
  }
  out.append(kCrlf.data(), kCrlf.size());
  return out;
}

std::string serialize_headers(const Headers& h) {
  std::string out;
  for (const auto& f : h.vec()) {
    out.append(f.first.data(), f.first.size());
    out.append(": ");
    out.append(f.second.data(), f.second.size());
    out.append(kCrlf.data(), kCrlf.size());
  }
  return out;
}

ChunkDecoder::Result ChunkDecoder::feed(std::span<const std::byte> in,
                                        std::span<const std::byte>& out) {
  out_.clear();
  out = std::span<const std::byte>(out_);
  if (failed_) return Result::Malformed;  // sticky
  if (done_) return Result::Terminal;     // sticky; trailing bytes are ignored

  Result res = Result::NeedMore;
  // `out` must be (re)published right before every return: out_ may reallocate
  // while the loop appends, so a span taken earlier would dangle.
  const auto ret = [&](Result r) {
    out = std::span<const std::byte>(out_);
    return r;
  };
  std::size_t i = 0;
  while (i < in.size()) {
    switch (st_) {
      case St::Size: {
        const std::size_t start = i;
        while (i < in.size() && in[i] != std::byte{'\n'}) ++i;
        const std::size_t take = i == in.size() ? i - start : i - start + 1;
        line_.append(reinterpret_cast<const char*>(in.data()) + start, take);
        i = start + take;
        if (line_.size() > kMaxFramingLineBytes) {
          failed_ = true;
          return ret(Result::Malformed);
        }
        if (line_.back() != '\n') return ret(res);  // size line split: more needed
        std::uint64_t size = 0;
        if (!parse_chunk_size_line(line_, size)) {
          failed_ = true;
          return ret(Result::Malformed);
        }
        line_.clear();
        left_ = size;
        st_ = size == 0U ? St::Trailer : St::Data;
        break;
      }
      case St::Data: {
        const std::size_t take =
            std::min<std::size_t>(static_cast<std::size_t>(left_), in.size() - i);
        const std::byte* p = in.data() + i;
        out_.insert(out_.end(), p, p + take);
        i += take;  // here `take` is already relative to the current i
        left_ -= take;
        if (left_ == 0U) st_ = St::DataCRLF;  // chunk data done; CRLF follows
        break;
      }
      case St::DataCRLF: {
        if (!cr_pending_) {
          if (in[i] != std::byte{'\r'}) {
            failed_ = true;
            return ret(Result::Malformed);
          }
          ++i;
          cr_pending_ = true;
          if (i == in.size()) break;  // CR consumed, LF arrives next feed
        }
        if (in[i] != std::byte{'\n'}) {
          failed_ = true;
          return ret(Result::Malformed);
        }
        ++i;
        cr_pending_ = false;
        st_ = St::Size;
        res = Result::ChunkComplete;  // a non-final chunk finished cleanly here
        break;
      }
      case St::Trailer: {  // after the 0-size chunk: *(trailer-field) CRLF
        const std::size_t start = i;
        while (i < in.size() && in[i] != std::byte{'\n'}) ++i;
        const std::size_t take = i == in.size() ? i - start : i - start + 1;
        line_.append(reinterpret_cast<const char*>(in.data()) + start, take);
        i = start + take;
        if (line_.size() > kMaxFramingLineBytes) {
          failed_ = true;
          return ret(Result::Malformed);
        }
        if (line_.back() != '\n') return ret(res);
        if (line_ == "\r\n") {  // empty line closes the chunked stream
          done_ = true;
          line_.clear();
          return ret(Result::Terminal);
        }
        if (!line_.ends_with(kCrlf)) {  // trailers must be CRLF-terminated too
          failed_ = true;
          return ret(Result::Malformed);
        }
        line_.clear();  // trailer content is parsed-and-ignored (http.md §2)
        break;
      }
    }
  }
  return ret(res);
}

std::string encode_chunk(std::span<const std::byte> bytes) {
  static constexpr char digits[] = "0123456789abcdef";
  std::string head;
  std::size_t n = bytes.size();
  if (n == 0) {
    head.push_back('0');
  } else {
    char buf[17];
    std::size_t i = sizeof buf;
    while (n > 0) {
      buf[--i] = digits[n & 0xfU];
      n >>= 4U;
    }
    head.append(buf + i, sizeof buf - i);
  }
  std::string out;
  out.reserve(head.size() + bytes.size() + 4);
  out.append(head);
  out.append(kCrlf.data(), kCrlf.size());
  out.append(reinterpret_cast<const char*>(bytes.data()), bytes.size());  // NOLINT
  out.append(kCrlf.data(), kCrlf.size());
  return out;
}

std::string encode_last_chunk() { return "0\r\n\r\n"; }

}  // namespace llmp::http
