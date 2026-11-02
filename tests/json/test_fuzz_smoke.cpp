// json.md §3: test_fuzz_smoke — deterministic mutation fuzz. The ASan/UBSan
// build is the judge: any crash/leak/UB aborts the process; we additionally
// assert the parse contract never throws and dumps of valid results reparse.
#include <llmp/json/json.hpp>
#include <llmp/test/test.hpp>

#include <random>
#include <string>
#include <vector>

using namespace llmp::json;

TEST(fuzz_smoke_1e5) {
  const std::vector<std::string> corpus = {
      "null", "true", "-0", "1.5e3", "\"str\\u00e9\"",
      "[1,2,[3,[4]]]", "{\"a\":1,\"b\":[true,null,\"s\"]}",
      "{\"model\":\"m\",\"messages\":[{\"role\":\"user\",\"content\":\"hi\"}]}",
      "{\"prompt\":[1,23],\"input_prefix\":\"p\"}",
      "{\"a\":{\"b\":{\"c\":{\"d\":[1,2,{\"e\":\"f\"}]}}}}",
  };
  const uint64_t seed = 0x20261101ULL;  // pinned; printed for reproducibility
  std::mt19937_64 rng(seed);
  std::cout << "fuzz seed: 0x" << std::hex << seed << std::dec << "\n";

  constexpr int kIters = 100000;
  size_t valid = 0;
  for (int i = 0; i < kIters; ++i) {
    std::string s = corpus[rng() % corpus.size()];
    if (s.empty()) continue;
    switch (rng() % 6) {
      case 0:  // flip a byte to another JSON-relevant char
        s[rng() % s.size()] = "\"\\{}[],:0ntr ue\rt\n\x01\xFF"[rng() % 18];
        break;
      case 1:  // truncate
        s.resize(rng() % s.size());
        break;
      case 2:  // insert a byte
        s.insert(rng() % (s.size() + 1), 1,
                 "\"\\{}[],:eE+-.\x00\x7F\xC3\x28"[rng() % 15]);
        break;
      case 3:  // delete a byte
        s.erase(rng() % s.size(), 1);
        break;
      case 4:  // duplicate a region
        { const size_t p = rng() % s.size();
          s.insert(p, s.substr(p, rng() % 8 + 1)); }
        break;
      default: break;  // unmutated sample
    }
    std::variant<Value, ParseError> r;
    r = parse(s);  // must never throw on any input
    if (auto* v = std::get_if<Value>(&r)) {
      ++valid;
      const std::string d1 = dump(*v);
      auto r2 = parse(d1);
      if (auto* v2 = std::get_if<Value>(&r2)) {
        CHECK_EQ(dump(*v2), d1);  // dump is stable under reparse
      } else {
        CHECK(false && "dump produced unparseable JSON");
      }
      canonical_prompt(*v);  // must not crash on any valid Value
    }
  }
  CHECK(valid > kIters / 10);  // sanity: a healthy share still parses
}

TEST_MAIN()
