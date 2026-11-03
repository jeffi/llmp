// <llmp/http/message.hpp> — Headers semantics, Request/Response shapes.
#include <llmp/http/message.hpp>

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <llmp/test/test.hpp>

using llmp::http::Headers;
using llmp::http::Method;
using llmp::http::Request;
using llmp::http::Response;
using llmp::http::to_string;

TEST(headers_lookup_is_case_insensitive) {
  Headers h;
  h.add("Content-Type", "application/json");
  h.add("X-LLMP-Backend", "jaguar");

  const auto exact = h.get("Content-Type");
  CHECK(exact.has_value());
  const std::string got_exact(exact.value_or(""));
  CHECK_EQ(got_exact, "application/json");

  const auto shuffled = h.get("cOnTeNt-tYPE");
  CHECK(shuffled.has_value());
  const std::string got_shuffled(shuffled.value_or(""));
  CHECK_EQ(got_shuffled, "application/json");

  const auto other = h.get("x-llmp-backend");
  CHECK(other.has_value());
  const std::string got_other(other.value_or(""));
  CHECK_EQ(got_other, "jaguar");

  CHECK_FALSE(h.get("Content-Length").has_value());
  CHECK_FALSE(h.contains("Missing"));
  CHECK(h.contains("CONTENT-LENGTH") == false);
  CHECK(h.contains("content-type"));
}

TEST(headers_preserves_insertion_order_and_original_case) {
  Headers h;
  h.add("X-Second", "2");
  h.add("x-first", "1");
  h.add("X-Third", "3");
  const std::vector<std::pair<std::string, std::string>> want = {
      {"X-Second", "2"}, {"x-first", "1"}, {"X-Third", "3"}};
  const auto& got = h.vec();
  CHECK_EQ(got.size(), want.size());
  for (std::size_t i = 0; i < want.size(); ++i) {
    const std::string got_name = got[i].first;
    const std::string got_value = got[i].second;
    CHECK_EQ(got_name, want[i].first);   // original case, original position
    CHECK_EQ(got_value, want[i].second);
  }
}

TEST(headers_get_returns_first_match) {
  Headers h;
  h.add("Set-Cookie", "a=1");
  h.add("set-cookie", "b=2");
  const auto first = h.get("SET-COOKIE");
  const std::string got(first.value_or(""));
  CHECK_EQ(got, "a=1");
}

TEST(headers_all_returns_every_match_in_order) {
  Headers h;
  h.add("Via", "one");
  h.add("X-Unrelated", "x");
  h.add("via", "two");
  const auto all = h.all("VIA");
  CHECK_EQ(all.size(), std::size_t{2});
  REQUIRE(all.size() == 2);
  const std::string first_value = all[0].second;
  const std::string second_value = all[1].second;
  CHECK_EQ(first_value, "one");
  CHECK_EQ(second_value, "two");
  // The returned pairs carry the original name spelling too.
  const std::string first_name = all[1].first;
  CHECK_EQ(first_name, "via");
}

TEST(headers_set_replaces_all_and_reports_whether_it_replaced) {
  Headers h;
  h.add("Content-Length", "5");
  h.add("Keep-Alive", "x");
  h.add("content-length", "6");

  CHECK(h.set("CONTENT-LENGTH", "42"));  // true: it replaced existing fields
  const auto all = h.all("content-length");
  CHECK_EQ(all.size(), std::size_t{1});  // replaced ALL, not just the first
  REQUIRE(all.size() == 1);
  const std::string value = all[0].second;
  CHECK_EQ(value, "42");
  // The position of the FIRST match is kept (insertion order preserved).
  const std::string first_name = h.vec()[0].first;
  CHECK_EQ(first_name, "Content-Length");
  CHECK_EQ(h.vec().size(), std::size_t{2});

  // set() on an absent field appends and reports false.
  CHECK_FALSE(h.set("X-New", "1"));
  CHECK_EQ(h.vec().size(), std::size_t{3});
  const std::string appended_name = h.vec()[2].first;
  CHECK_EQ(appended_name, "X-New");
  const auto appended = h.get("x-new");
  const std::string appended_value(appended.value_or(""));
  CHECK_EQ(appended_value, "1");
}

TEST(headers_erase_removes_all_matches_case_insensitively) {
  Headers h;
  h.add("Connection", "keep-alive");
  h.add("X-Keep", "1");
  h.add("connection", "close");
  h.erase("CONNECTION");
  CHECK_FALSE(h.contains("Connection"));
  CHECK_EQ(h.vec().size(), std::size_t{1});
  REQUIRE(h.vec().size() == 1);
  const std::string left = h.vec()[0].first;
  CHECK_EQ(left, "X-Keep");
  h.erase("Nothing-Here");  // no-op, must not disturb anything
  CHECK_EQ(h.vec().size(), std::size_t{1});
}

TEST(headers_empty_state) {
  Headers h;
  CHECK_EQ(h.vec().size(), std::size_t{0});
  CHECK_FALSE(h.contains("Anything"));
  CHECK_FALSE(h.get("Anything").has_value());
  CHECK_EQ(h.all("Anything").size(), std::size_t{0});
}

TEST(method_to_string_table) {
  const std::string_view get = to_string(Method::Get);
  const std::string_view post = to_string(Method::Post);
  const std::string_view head = to_string(Method::Head);
  const std::string_view options = to_string(Method::Options);
  const std::string_view del = to_string(Method::Delete);
  CHECK_EQ(get, "GET");
  CHECK_EQ(post, "POST");
  CHECK_EQ(head, "HEAD");
  CHECK_EQ(options, "OPTIONS");
  CHECK_EQ(del, "DELETE");
}

TEST(request_defaults_and_construction) {
  Request req;
  CHECK(req.method == Method::Get);
  CHECK_EQ(req.path.size(), std::size_t{0});
  CHECK_EQ(req.query.size(), std::size_t{0});
  CHECK_EQ(req.body.size(), std::size_t{0});
  CHECK_EQ(req.client_addr.size(), std::size_t{0});

  req.method = Method::Post;
  req.path = "/v1/chat/completions";
  req.query = "stream=true";
  req.client_addr = "127.0.0.1:55555";
  req.headers.add("Content-Type", "application/json");
  const std::string body_text = "{\"model\":\"q\"}";
  for (const char c : body_text)
    req.body.push_back(static_cast<std::byte>(static_cast<unsigned char>(c)));

  CHECK(req.method == Method::Post);
  const std::string path = req.path;
  const std::string query = req.query;
  CHECK_EQ(path, "/v1/chat/completions");
  CHECK_EQ(query, "stream=true");
  CHECK_EQ(req.body.size(), body_text.size());
  // path/query are NOT url-decoded by the message type (split only, §2).
  const std::string encoded = "%20path";
  Request enc;
  enc.path = "/" + encoded;
  const std::string enc_path = enc.path;
  CHECK_EQ(enc_path, "/%20path");
}

TEST(response_defaults_and_construction) {
  Response resp;
  CHECK_EQ(resp.status, 0);
  CHECK_EQ(resp.headers.vec().size(), std::size_t{0});
  CHECK_EQ(resp.body.size(), std::size_t{0});

  resp.status = 200;
  resp.headers.add("Content-Type", "text/event-stream");
  const std::string payload = "data: hi\n\n";
  for (const char c : payload)
    resp.body.push_back(static_cast<std::byte>(static_cast<unsigned char>(c)));
  CHECK_EQ(resp.status, 200);
  const auto ct = resp.headers.get("content-type");
  const std::string got(ct.value_or(""));
  CHECK_EQ(got, "text/event-stream");
  CHECK_EQ(resp.body.size(), payload.size());
}

TEST_MAIN()
