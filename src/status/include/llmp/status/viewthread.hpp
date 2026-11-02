#pragma once
#include <atomic>
#include <memory>
#include <vector>

#include <llmp/status/model.hpp>
#include <llmp/status/view.hpp>
#include <llmp/util/time.hpp>

namespace llmp::status {

class ViewThread {   // owns one thread; wakes on model change or tick
 public:
  ViewThread(StatusModel&, std::vector<std::unique_ptr<View>>,
            util::Duration tick, std::atomic<bool>& stop);
  void start(); void join();
  // NOTE(m0): M0 ctor ignores its args; real member state (thread + condvar)
  // lands at M4 (fields would trip -Wunused-private-field as inert stubs).
};

}  // namespace llmp::status
