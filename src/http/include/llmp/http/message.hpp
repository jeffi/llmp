#pragma once
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace llmp::http {

using Bytes = std::vector<std::byte>;
enum class Method { Get, Post, Head, Options, Delete };
std::string_view to_string(Method);

class Headers {                 // preserves insertion + original case; lookup
 public:                        // is case-insensitive
  void add(std::string name, std::string value);
  bool set(std::string_view name, std::string value);   // replaces all
  std::optional<std::string_view> get(std::string_view name) const;
  std::vector<std::pair<std::string, std::string>> all(std::string_view) const;
  bool contains(std::string_view) const;
  void erase(std::string_view);
  const std::vector<std::pair<std::string, std::string>>& vec() const;

 private:
  std::vector<std::pair<std::string, std::string>> fields_;  // M0 storage
};

struct Request  { Method method = Method::Get;
                  std::string path, query;      // split at '?', no decoding applied
                  Headers headers; Bytes body;  // body fully read (capped by server)
                  std::string client_addr; };   // "ip:port" of peer
struct Response { int status = 0; Headers headers; Bytes body; };

}  // namespace llmp::http
