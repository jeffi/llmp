#pragma once
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include <llmp/status/model.hpp>
#include <llmp/status/view.hpp>
#include <llmp/util/time.hpp>

namespace llmp::status {

class ViewThread {   // owns one thread; wakes on model change or tick
 public:
  ViewThread(StatusModel&, std::vector<std::unique_ptr<View>>,
             util::Duration tick, std::atomic<bool>& stop);
  ~ViewThread();  // joins if not joined (thread ownership RAII;
                           // detach() prohibited — llmp-spec §4.4). NOTE(m0):
                           // absent from the stub; required by the real
                           // std::thread member (implicit dtor would
                           // std::terminate on a joinable thread).
  void start(); void join();
  // NOTE(m0): M0 ctor ignores its args; real member state (thread + condvar)
  // lands at M4 (fields would trip -Wunused-private-field as inert stubs).
  // M2: implemented here (T5 of the pinned thread inventory, llmp-spec §4.4 —
  // the join is last so views can log their own retirement); private storage
  // only, public signatures unchanged.

 private:
  void run();  // thread body

  StatusModel& model_;
  std::vector<std::unique_ptr<View>> views_;
  util::Duration tick_;
  std::atomic<bool>& stop_;
  std::thread th_;
  bool started_ = false;
  bool quit_ = false;                 // join() requested (also wakes the wait)
  std::mutex cv_mtx_;                 // guards wake_gen_/quit_ (leaf)
  std::condition_variable cv_;
  uint64_t wake_gen_ = 0;             // bumped by model emit (wakes render)
};

}  // namespace llmp::status
