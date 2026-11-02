// util.md §3 test_options: validate() catches each constraint listed in
// llmp-spec §5.1 (backends non-empty, unique names, ports in range,
// speed > 0, slots >= 1) plus §7.3's retries >= 1.
#include <llmp/test/test.hpp>

#include <llmp/util/options.hpp>

#include <cmath>
#include <string>

using namespace llmp::util;

namespace {

Options baseline() {
  Options o;
  BackendOpt b;
  b.name = "jaguar";
  b.host = "127.0.0.1";
  b.port = 18001;
  o.backends.push_back(b);
  return o;
}

}  // namespace

TEST(valid_baseline) {
  CHECK_EQ(validate(baseline()), "");
}

TEST(valid_with_indefinite_queue_timeout) {
  Options o = baseline();
  o.queue_timeout = indefinite();
  CHECK_EQ(validate(o), "");
}

TEST(empty_backends_rejected) {
  Options o;
  const std::string v = validate(o);
  CHECK_FALSE(v.empty());
  CHECK_CONTAINS(v, "--backend");
}

TEST(duplicate_backend_names_rejected) {
  Options o = baseline();
  BackendOpt b2;
  b2.name = "jaguar";
  b2.host = "127.0.0.2";
  b2.port = 18002;
  o.backends.push_back(b2);
  const std::string v = validate(o);
  CHECK_FALSE(v.empty());
  CHECK_CONTAINS(v, "duplicate");
  CHECK_CONTAINS(v, "jaguar");
}

TEST(empty_backend_name_rejected) {
  Options o = baseline();
  BackendOpt b2;
  b2.name = "";
  b2.host = "h";
  b2.port = 1;
  o.backends.push_back(b2);
  CHECK_FALSE(validate(o).empty());
}

TEST(backend_port_zero_rejected) {
  Options o = baseline();
  o.backends[0].port = 0;
  const std::string v = validate(o);
  CHECK_FALSE(v.empty());
  CHECK_CONTAINS(v, "port");
  CHECK_CONTAINS(v, "jaguar");
}

TEST(slots_below_one_rejected) {
  for (int slots : {0, -3}) {
    Options o = baseline();
    o.backends[0].slots = slots;
    const std::string v = validate(o);
    CHECK_FALSE(v.empty());
    CHECK_CONTAINS(v, "slots");
  }
}

TEST(speed_must_be_positive) {
  for (double s : {0.0, -1.0}) {
    Options o = baseline();
    o.backends[0].speed = s;
    const std::string v = validate(o);
    CHECK_FALSE(v.empty());
    CHECK_CONTAINS(v, "speed");
  }
  Options o = baseline();
  o.backends[0].speed = HUGE_VAL;  // non-finite (e.g. from a "1e999" style value)
  CHECK_FALSE(validate(o).empty());
}

TEST(retries_below_one_rejected) {
  for (int n : {0, -1}) {
    Options o = baseline();
    o.retries = n;
    const std::string v = validate(o);
    CHECK_FALSE(v.empty());
    CHECK_CONTAINS(v, "--retries");
  }
}

TEST(listen_port_zero_allowed_ephemeral) {
  Options o = baseline();
  o.listen_port = 0;  // ephemeral bind is legal (§ test_argparse --port 0)
  CHECK_EQ(validate(o), "");
}

TEST(negative_durations_rejected_indefinite_allowed) {
  Options o = baseline();
  o.queue_timeout = Duration(-5);
  CHECK_FALSE(validate(o).empty());

  o = baseline();
  o.cache_reserve = Duration(-1);  // this one IS the indefinite sentinel
  CHECK_EQ(validate(o), "");

  o = baseline();
  o.status_interval = Duration(-42);
  CHECK_FALSE(validate(o).empty());

  o = baseline();
  o.session_ttl = Duration(-2);
  CHECK_FALSE(validate(o).empty());
}

TEST(boundaries_and_sanity_floors) {
  Options o = baseline();
  o.prefix_block = 0;  // digest checkpoints divide by this
  CHECK_FALSE(validate(o).empty());

  o = baseline();
  o.max_bindings = 0;
  CHECK_FALSE(validate(o).empty());

  o = baseline();
  o.max_clients = 0;
  CHECK_FALSE(validate(o).empty());

  o = baseline();
  o.warm_penalty = -0.01;
  CHECK_FALSE(validate(o).empty());

  // Legal edge values.
  o = baseline();
  o.cache_reserve = Duration(0);   // 0 disables reservation (§9)
  o.health_interval = Duration(0);  // 0 disables probing → trust mode (§7.4)
  o.status_interval = Duration(0);  // 0 disables status line (§9)
  o.warm_penalty = 0.0;             // multiplier 0 allowed
  CHECK_EQ(validate(o), "");
}

TEST_MAIN()
