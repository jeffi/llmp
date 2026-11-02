#include <llmp/status/viewthread.hpp>

#include "status_internal.hpp"

#include <algorithm>
#include <utility>

namespace llmp::status {

namespace {
// wake-registry backing (detail:: API in status_internal.hpp). The mutex is
// a leaf, taken only UNDER L4 (from emit→notify) or alone (register/
// unregister on the app thread) — never held while acquiring L4, so L4 stays
// leaf in the observable lock graph (llmp-spec §4.4).
std::mutex& reg_mtx() {
  static std::mutex m;
  return m;
}
std::unordered_map<const StatusModel*, std::function<void()>>* regs() {
  static std::unordered_map<const StatusModel*, std::function<void()>> r;
  return &r;
}
}  // namespace

namespace detail {
void register_view_wake(const StatusModel* model, std::function<void()> wake) {
  std::lock_guard<std::mutex> g(reg_mtx());
  (*regs())[model] = std::move(wake);
}
void unregister_view_wake(const StatusModel* model) {
  std::lock_guard<std::mutex> g(reg_mtx());
  regs()->erase(model);
}
void notify_view_wake(const StatusModel* model) {
  // Called from StatusModel::emit() under L4 (status.md §4: "notify … inside
  // the lock"). Invoke the wake under the registry lock so unregister (which
  // runs before the ViewThread's last instruction) cannot race the callback
  // against ViewThread destruction. The callback itself only touches the
  // ViewThread's leaf cv_mtx_ + condvar.
  std::lock_guard<std::mutex> g(reg_mtx());
  auto it = regs()->find(model);
  if (it != regs()->end()) it->second();
}
}  // namespace detail

ViewThread::ViewThread(StatusModel& model, std::vector<std::unique_ptr<View>> views,
                       util::Duration tick, std::atomic<bool>& stop)
    : model_(model), views_(std::move(views)), tick_(tick), stop_(stop) {
  // A non-positive/indefinite tick would busy-spin or never poll stop_; the
  // wake+drain design makes the tick a liveness bound, not a delivery
  // mechanism, so clamping is behavior-safe (report judgment).
  if (tick_ <= util::Duration(0) || util::is_indefinite(tick_)) tick_ = util::Duration(100);
}

void ViewThread::start() {
  if (started_) return;  // idempotent
  started_ = true;
  detail::register_view_wake(
      &model_, [this] {
        // Runs on an emitting thread, under L4. Bumping the generation under
        // cv_mtx_ closes the lost-wakeup window (predicate re-checked at
        // wait_for entry under the same lock).
        std::lock_guard<std::mutex> g(cv_mtx_);
        wake_gen_ += 1;
        cv_.notify_all();
      });
  th_ = std::thread([this] { run(); });
}

void ViewThread::join() {
  if (!started_) return;
  {
    std::lock_guard<std::mutex> g(cv_mtx_);
    quit_ = true;
  }
  cv_.notify_all();
  if (th_.joinable()) th_.join();  // detach() prohibited (§4.4)
  started_ = false;
  detail::unregister_view_wake(&model_);  // in case run() never got to it
}

ViewThread::~ViewThread() {
  join();  // own your thread; detach() prohibited (§4.4)
}

void ViewThread::run() {
  const util::Duration render_period = tick_;
  // Stop-flag re-check slices ≤ 250 ms mirror the kernel's wait law (§4.4)
  // so a set stop_ is observed promptly even with a long render tick.
  const util::Duration slice = std::min(render_period, util::Duration(250));
  auto next_render = util::now();

  for (;;) {
    bool woke = false;
    bool stopping = false;
    {
      std::unique_lock<std::mutex> lk(cv_mtx_);
      const uint64_t seen = wake_gen_;
      cv_.wait_for(lk, slice, [this, seen] {
        return quit_ || stop_.load(std::memory_order_relaxed) || wake_gen_ != seen;
      });
      woke = wake_gen_ != seen;
      stopping = quit_ || stop_.load(std::memory_order_relaxed);  // read quit_
    }                                        // under cv_mtx_ (join writes it
    const util::TimePoint now = util::now(); // there — TSan pinned)
    if (woke || now >= next_render) {  // render on model change OR tick
      next_render = now + render_period;
      for (auto& v : views_) {
        if (!v) continue;
        try {
          v->render(now, model_);
        } catch (...) {  // a faulty view must never kill T5 (in-band)
        }
      }
    }
    if (stopping) break;
  }
  // Drain fully on stop: one final render flushes pending events — T5 joins
  // last so it can still log its own retirement (§4.4 join order).
  const util::TimePoint now = util::now();
  for (auto& v : views_) {
    if (!v) continue;
    try {
      v->render(now, model_);
    } catch (...) {
    }
  }
  detail::unregister_view_wake(&model_);
}

}  // namespace llmp::status
