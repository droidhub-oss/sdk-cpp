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
 * connection's event thread (input, the e-stop, the link, its timer), so the
 * order is the order things happened; close() and the getters work from any
 * thread.
 */
struct FailsafeImpl : std::enable_shared_from_this<FailsafeImpl> {
  FailsafeImpl(std::shared_ptr<Core> core, const FailsafeOptions& options);
  ~FailsafeImpl();

  /** Subscribe, and announce a stop at once (asynchronously) when the connection is already unsafe. */
  void start();
  void close();

  FailsafeState state() const;
  std::optional<FailsafeReason> reason() const;

  Hub<FailsafeReason> stopped;
  Hub<> resumed;

 private:
  void input(const Message& message);
  void stop(FailsafeReason reason);
  void clearTimer();

  std::weak_ptr<Core> core_;
  const double timeoutMs_;
  /** Unset: every topic. */
  std::optional<std::set<std::string>> topics_;

  mutable std::mutex mu_;
  FailsafeState state_ = FailsafeState::Idle;
  std::optional<FailsafeReason> reason_;
  /** Who sent the input that's keeping it active; unset when a server sent it. */
  std::optional<std::string> sender_;
  std::uint64_t timer_ = 0;
  bool closed_ = false;
  std::vector<Off> offs_;
};

}  // namespace droidhub::detail
