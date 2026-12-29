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
#include <mutex>
#include <thread>
#include <utility>

namespace droidhub::detail {

class Dispatcher {
 public:
  using Clock = std::chrono::steady_clock;
  using Task = std::function<void()>;

  Dispatcher() : thread_([this] { run(); }) {}
  ~Dispatcher() { stop(); }
  Dispatcher(const Dispatcher&) = delete;
  Dispatcher& operator=(const Dispatcher&) = delete;

  /** Run `task` after everything already queued. */
  std::uint64_t post(Task task) { return at(Clock::now(), std::move(task)); }

  /** Run `task` after `ms` milliseconds. Returns an id for cancel(). */
  std::uint64_t after(double ms, Task task) {
    return at(Clock::now() + std::chrono::microseconds(static_cast<std::int64_t>(ms * 1000)), std::move(task));
  }

  /** Drop a task that hasn't run yet. Called on the dispatcher's own thread, it can't race the task. */
  void cancel(std::uint64_t id) {
    std::lock_guard<std::mutex> lock(mu_);
    for (auto it = queue_.begin(); it != queue_.end(); ++it) {
      if (it->second.first == id) {
        queue_.erase(it);
        return;
      }
    }
  }

  bool onThread() const { return std::this_thread::get_id() == thread_.get_id(); }

  /** Finish the task running now, drop the rest, end the thread. */
  void stop() {
    {
      std::lock_guard<std::mutex> lock(mu_);
      if (stopped_) return;
      stopped_ = true;
      queue_.clear();
    }
    cv_.notify_all();
    if (!thread_.joinable()) return;
    if (onThread()) {
      thread_.detach();  // stopped from one of its own tasks: it ends after this one
    } else {
      thread_.join();
    }
  }

 private:
  std::uint64_t at(Clock::time_point when, Task task) {
    std::uint64_t id;
    {
      std::lock_guard<std::mutex> lock(mu_);
      if (stopped_) return 0;
      id = ++nextId_;
      // Same due time: insertion order, so posted tasks keep their order.
      queue_.emplace(std::make_pair(when, id), std::make_pair(id, std::move(task)));
    }
    cv_.notify_all();
    return id;
  }

  void run() {
    std::unique_lock<std::mutex> lock(mu_);
    while (!stopped_) {
      if (queue_.empty()) {
        cv_.wait(lock);
        continue;
      }
      auto due = queue_.begin()->first.first;
      if (Clock::now() < due) {
        cv_.wait_until(lock, due);
        continue;
      }
      Task task = std::move(queue_.begin()->second.second);
      queue_.erase(queue_.begin());
      lock.unlock();
      try {
        task();
      } catch (...) {
        // A handler that throws mustn't take the connection's thread down with it.
      }
      lock.lock();
    }
  }

  std::mutex mu_;
  std::condition_variable cv_;
  std::multimap<std::pair<Clock::time_point, std::uint64_t>, std::pair<std::uint64_t, Task>> queue_;
  std::uint64_t nextId_ = 0;
  bool stopped_ = false;
  std::thread thread_;
};

}  // namespace droidhub::detail
