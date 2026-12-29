#pragma once

// A list of handlers for one event. Subscribing and unsubscribing work from
// any thread; emit() calls a snapshot of the handlers without holding the
// lock, so a handler may unsubscribe itself or subscribe others.

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#include "droidhub/types.h"

namespace droidhub::detail {

template <typename... Args>
class Hub {
 public:
  using Handler = std::function<void(Args...)>;

  Off on(Handler handler) {
    auto id = state_->add(std::move(handler));
    std::weak_ptr<State> weak = state_;
    return [weak, id] {
      if (auto state = weak.lock()) state->remove(id);
    };
  }

  /** Calls every handler; one that throws doesn't keep the rest (a failsafe among them) from hearing it. */
  void emit(Args... args) const {
    for (auto& handler : state_->snapshot()) {
      try {
        handler(args...);
      } catch (...) {
      }
    }
  }

  bool empty() const { return state_->snapshot().empty(); }

 private:
  struct State {
    std::mutex mu;
    std::uint64_t next = 0;
    std::vector<std::pair<std::uint64_t, std::shared_ptr<Handler>>> handlers;

    std::uint64_t add(Handler h) {
      std::lock_guard<std::mutex> lock(mu);
      handlers.emplace_back(++next, std::make_shared<Handler>(std::move(h)));
      return next;
    }
    void remove(std::uint64_t id) {
      std::lock_guard<std::mutex> lock(mu);
      for (auto it = handlers.begin(); it != handlers.end(); ++it) {
        if (it->first == id) {
          handlers.erase(it);
          return;
        }
      }
    }
    std::vector<Handler> snapshot() {
      std::lock_guard<std::mutex> lock(mu);
      std::vector<Handler> out;
      out.reserve(handlers.size());
      for (auto& entry : handlers) out.push_back(*entry.second);
      return out;
    }
  };
  std::shared_ptr<State> state_ = std::make_shared<State>();
};

}  // namespace droidhub::detail
