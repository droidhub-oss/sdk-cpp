#pragma once

#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "droidhub/connection.h"
#include "hub.h"

namespace droidhub::detail {

class Core;

/**
 * The failsafe's logic. Everything that changes its state runs on the
 * connection's event thread (start, input, the e-stop, the link, its timer),
 * so the order is the order things happened; close(), onStop() and the
 * getters work from any thread. The connection keeps it alive until it ends,
 * so dropping the app's handle doesn't turn it off.
 */
struct FailsafeImpl : std::enable_shared_from_this<FailsafeImpl> {
  FailsafeImpl(std::shared_ptr<Core> core, const FailsafeOptions& options);
  ~FailsafeImpl();

  /** On the event thread: subscribe, and start stopped when the connection is already unsafe. */
  void start();
  bool started() const;
  void close();

  FailsafeState state() const;
  std::optional<FailsafeReason> reason() const;

  /** Adds a stop handler. One added while an initial stop is pending hears it once, on the event thread. */
  Off onStop(std::function<void(FailsafeReason)> handler);
  Off onResume(std::function<void()> handler);

 private:
  void input(const Message& message);
  void stop(FailsafeReason reason);
  void clearTimer();

  std::weak_ptr<Core> core_;
  const double timeoutMs_;
  /** Unset: every topic. */
  std::optional<std::set<std::string>> topics_;

  Hub<FailsafeReason> stopped_;
  Hub<> resumed_;

  mutable std::mutex mu_;
  bool started_ = false;
  FailsafeState state_ = FailsafeState::Idle;
  std::optional<FailsafeReason> reason_;
  /** It started stopped and nothing has happened since: handlers added now hear that stop. */
  std::optional<FailsafeReason> initialPending_;
  /** Who sent the input that's keeping it active; unset when a server sent it. */
  std::optional<std::string> sender_;
  std::uint64_t timer_ = 0;
  bool closed_ = false;
  std::vector<Off> offs_;
};

}  // namespace droidhub::detail
