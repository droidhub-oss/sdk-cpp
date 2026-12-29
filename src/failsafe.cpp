#include <cmath>

#include "core.h"
#include "failsafe_impl.h"

namespace droidhub::detail {

FailsafeImpl::FailsafeImpl(std::shared_ptr<Core> core, const FailsafeOptions& options)
    : core_(core), timeoutMs_(options.timeoutMs) {
  if (!std::isfinite(options.timeoutMs) || options.timeoutMs < 0)
    throw Error("invalid_request", "failsafe timeoutMs must be a number of milliseconds, 0 or more.");
  if (options.topics) {
    bool every = false;
    for (auto& t : *options.topics) every = every || t == "*";
    if (!every) topics_ = std::set<std::string>(options.topics->begin(), options.topics->end());
  }
}

FailsafeImpl::~FailsafeImpl() {
  for (auto& off : offs_) off();
}

void FailsafeImpl::start() {
  auto core = core_.lock();
  if (!core) return;
  std::weak_ptr<FailsafeImpl> weak = weak_from_this();
  auto with = [weak](auto fn) {
    return [weak, fn](auto&&... args) {
      if (auto self = weak.lock()) fn(*self, args...);
    };
  };
  offs_.push_back(core->input.on(with([](FailsafeImpl& f, const Message& m) { f.input(m); })));
  offs_.push_back(core->estopChanged.on(with([](FailsafeImpl& f, const std::optional<Estop>& e) {
    if (e) f.stop(FailsafeReason::Estop);
  })));
  offs_.push_back(core->reconnecting.on(with([](FailsafeImpl& f) { f.stop(FailsafeReason::Reconnecting); })));
  offs_.push_back(core->disconnected.on(with([](FailsafeImpl& f, const std::string&) {
    f.stop(FailsafeReason::Disconnected);
    f.close();
  })));
  offs_.push_back(core->left.on(with([](FailsafeImpl& f, const Participant& p) {
    bool theirs;
    {
      std::lock_guard<std::mutex> lock(f.mu_);
      theirs = f.sender_ && *f.sender_ == p.identity;
    }
    if (theirs) f.stop(FailsafeReason::SenderLeft);
  })));

  // Already unsafe: start stopped, and say so once the caller has had a chance to listen.
  std::optional<FailsafeReason> initial;
  if (core->state() == ConnectionState::Disconnected) initial = FailsafeReason::Disconnected;
  else if (core->state() == ConnectionState::Reconnecting) initial = FailsafeReason::Reconnecting;
  else if (core->estop()) initial = FailsafeReason::Estop;
  if (!initial) return;
  {
    std::lock_guard<std::mutex> lock(mu_);
    state_ = FailsafeState::Stopped;
    reason_ = initial;
  }
  core->events().post([weak, initial] {
    auto self = weak.lock();
    if (!self) return;
    {
      std::lock_guard<std::mutex> lock(self->mu_);
      if (self->closed_ || self->state_ != FailsafeState::Stopped || self->reason_ != initial) return;
    }
    self->stopped.emit(*initial);
    if (*initial == FailsafeReason::Disconnected) self->close();
  });
}

FailsafeState FailsafeImpl::state() const {
  std::lock_guard<std::mutex> lock(mu_);
  return state_;
}

std::optional<FailsafeReason> FailsafeImpl::reason() const {
  std::lock_guard<std::mutex> lock(mu_);
  return reason_;
}

void FailsafeImpl::clearTimer() {
  // Called with mu_ held.
  if (!timer_) return;
  if (auto core = core_.lock()) core->events().cancel(timer_);
  timer_ = 0;
}

void FailsafeImpl::input(const Message& message) {
  if (topics_ && !topics_->count(message.topic)) return;
  auto core = core_.lock();
  if (!core) return;
  // Nothing moves while the link is down or the room is e-stopped, whatever arrives:
  // as of when it arrived, not as of now.
  if (!core->safeForInput()) return;
  bool resume = false;
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (closed_) return;
    sender_ = message.from;
    clearTimer();
    if (timeoutMs_ > 0) {
      std::weak_ptr<FailsafeImpl> weak = weak_from_this();
      timer_ = core->events().after(timeoutMs_, [weak] {
        if (auto self = weak.lock()) self->stop(FailsafeReason::Timeout);
      });
    }
    if (state_ == FailsafeState::Active) return;
    resume = state_ == FailsafeState::Stopped;
    state_ = FailsafeState::Active;
    reason_.reset();
  }
  if (resume) resumed.emit();
}

void FailsafeImpl::stop(FailsafeReason reason) {
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (closed_ || state_ == FailsafeState::Stopped) return;
    // Silence and a sender leaving only matter once input has started; the e-stop and the link always do.
    if ((reason == FailsafeReason::Timeout || reason == FailsafeReason::SenderLeft) && state_ != FailsafeState::Active)
      return;
    clearTimer();
    sender_.reset();
    state_ = FailsafeState::Stopped;
    reason_ = reason;
  }
  stopped.emit(reason);
}

void FailsafeImpl::close() {
  std::vector<Off> offs;
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (closed_) return;
    closed_ = true;
    clearTimer();
    offs.swap(offs_);
  }
  for (auto& off : offs) off();
}

}  // namespace droidhub::detail

namespace droidhub {

FailsafeState Failsafe::state() const { return impl_->state(); }
std::optional<FailsafeReason> Failsafe::reason() const { return impl_->reason(); }
Off Failsafe::onStop(std::function<void(FailsafeReason)> handler) { return impl_->stopped.on(std::move(handler)); }
Off Failsafe::onResume(std::function<void()> handler) { return impl_->resumed.on(std::move(handler)); }
void Failsafe::close() { impl_->close(); }

}  // namespace droidhub
