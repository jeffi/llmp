#include <llmp/http/message.hpp>

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace llmp::http {
namespace {

// ASCII-lowercase compare: HTTP field names are case-insensitive (RFC 9110
// §5.1) and llmp never case-folds anything but ASCII.
bool name_equal(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) return false;
  for (std::size_t i = 0; i < a.size(); ++i) {
    char x = a[i];
    char y = b[i];
    if (x >= 'A' && x <= 'Z') x = static_cast<char>(x - 'A' + 'a');
    if (y >= 'A' && y <= 'Z') y = static_cast<char>(y - 'A' + 'a');
    if (x != y) return false;
  }
  return true;
}

}  // namespace

std::string_view to_string(Method m) {
  switch (m) {
    case Method::Get: return "GET";
    case Method::Post: return "POST";
    case Method::Head: return "HEAD";
    case Method::Options: return "OPTIONS";
    case Method::Delete: return "DELETE";
  }
  return "GET";  // unreachable: the switch covers every enumerator
}

void Headers::add(std::string name, std::string value) {
  fields_.emplace_back(std::move(name), std::move(value));
}

bool Headers::set(std::string_view name, std::string value) {
  // Replace ALL matches, keeping the position of the first one so a set() on
  // an existing field does not reshuffle the insertion order.
  std::size_t first = fields_.size();
  for (std::size_t i = 0; i < fields_.size(); ++i) {
    if (name_equal(fields_[i].first, name)) {
      if (first == fields_.size()) {
        fields_[i].second = std::move(value);
        first = i;
      } else {
        fields_.erase(fields_.begin() + static_cast<std::ptrdiff_t>(i));
        --i;  // re-examine the slot that just shifted down
      }
    }
  }
  if (first == fields_.size()) {
    fields_.emplace_back(std::string(name), std::move(value));
    return false;  // nothing existed to replace
  }
  return true;
}

std::optional<std::string_view> Headers::get(std::string_view name) const {
  for (const auto& f : fields_)
    if (name_equal(f.first, name)) return std::string_view(f.second);
  return std::nullopt;
}

std::vector<std::pair<std::string, std::string>> Headers::all(
    std::string_view name) const {
  std::vector<std::pair<std::string, std::string>> out;
  for (const auto& f : fields_)
    if (name_equal(f.first, name)) out.push_back(f);
  return out;
}

bool Headers::contains(std::string_view name) const {
  return get(name).has_value();
}

void Headers::erase(std::string_view name) {
  std::size_t out = 0;
  for (std::size_t i = 0; i < fields_.size(); ++i) {
    if (name_equal(fields_[i].first, name)) continue;
    if (out != i) fields_[out] = std::move(fields_[i]);  // never self-move
    ++out;
  }
  fields_.resize(out);
}

const std::vector<std::pair<std::string, std::string>>& Headers::vec() const {
  return fields_;
}

}  // namespace llmp::http
