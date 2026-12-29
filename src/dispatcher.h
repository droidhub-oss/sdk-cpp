#pragma once

// One thread that runs tasks in order, now or after a delay. A connection
// runs every app handler on one of these, so handlers never run at the same
// time and never on the media engine's own thread (where blocking calls
// would deadlock).

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

namespace droidhub::detail {

class Dispatcher {
 public:
  using Clock = std::chrono::steady_clock;
  using Task = std::function<void()>;

  Dispatcher() : state_(std::make_shared<State>()) {
    // The thread owns the state too: stopped from one of its own tasks (the
    // owner destroyed mid-handler), it finishes that task and ends cleanly.
    thread_ = std::thread([state = state_] { run(*state); });
  }
  ~Dispatcher() { stop(); }
  Dispatcher(const Dispatcher&) = delete;
  Dispatcher& operator=(const Dispatcher&) = delete;

  /** Run `task` after everything already queued. Returns 0 once stopped. */
  std::uint64_t post(Task task) { return at(Clock::now(), std::move(task)); }

  /** Run `task` after `ms` milliseconds. Returns an id for cancel(), or 0 once stopped. */
  std::uint64_t after(double ms, Task task) {
    return at(Clock::now() + std::chrono::microseconds(static_cast<std::int64_t>(ms * 1000)), std::move(task));
  }

  /** Drop a task that hasn't run yet. Called on the dispatcher's own thread, it can't race the task. */
  void cancel(std::uint64_t id) {
    std::lock_guard<std::mutex> lock(state_->mu);
    auto& queue = state_->queue;
    for (auto it = queue.begin(); it != queue.end(); ++it) {
      if (it->second.first == id) {
        queue.erase(it);
        return;
      }
    }
  }

  bool onThread() const { return std::this_thread::get_id() == threadId_(); }

  /** Finish the task running now, drop the rest, end the thread. */
  void stop() {
    {
      std::lock_guard<std::mutex> lock(state_->mu);
      if (state_->stopped) return;
      state_->stopped = true;
      state_->queue.clear();
    }
    state_->cv.notify_all();
    if (!thread_.joinable()) return;
    if (onThread()) {
      thread_.detach();  // stopped from one of its own tasks: it ends after this one
    } else {
      thread_.join();
    }
  }

 private:
  struct State {
    std::mutex mu;
    std::condition_variable cv;
    std::multimap<std::pair<Clock::time_point, std::uint64_t>, std::pair<std::uint64_t, Task>> queue;
    std::uint64_t nextId = 0;
    bool stopped = false;
  };

  std::thread::id threadId_() const { return thread_.get_id(); }

  std::uint64_t at(Clock::time_point when, Task task) {
    std::uint64_t id;
    {
      std::lock_guard<std::mutex> lock(state_->mu);
      if (state_->stopped) return 0;
      id = ++state_->nextId;
      // Same due time: insertion order, so posted tasks keep their order.
      state_->queue.emplace(std::make_pair(when, id), std::make_pair(id, std::move(task)));
    }
    state_->cv.notify_all();
    return id;
  }

  static void run(State& s) {
    std::unique_lock<std::mutex> lock(s.mu);
    while (!s.stopped) {
      if (s.queue.empty()) {
        s.cv.wait(lock);
        continue;
      }
      auto due = s.queue.begin()->first.first;
      if (Clock::now() < due) {
        s.cv.wait_until(lock, due);
        continue;
      }
      Task task = std::move(s.queue.begin()->second.second);
      s.queue.erase(s.queue.begin());
      lock.unlock();
      try {
        task();
      } catch (...) {
        // A handler that throws mustn't take the connection's thread down with it.
      }
      task = nullptr;  // release what it captured before taking the lock again
      lock.lock();
    }
  }

  std::shared_ptr<State> state_;
  std::thread thread_;
};

}  // namespace droidhub::detail
