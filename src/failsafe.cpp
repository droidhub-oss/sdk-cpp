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
  std::weak_ptr<FailsafeImpl> weak = weak_from_this();
  auto with = [weak](auto fn) {
    return [weak, fn](auto&&... args) {
      if (auto self = weak.lock()) fn(*self, args...);
    };
  };

  // Already unsafe, as of the events handled so far: start stopped.
  std::optional<FailsafeReason> initial;
  std::vector<Off> offs;
  if (!core || core->closed()) {
    initial = FailsafeReason::Disconnected;
  } else {
    offs.push_back(core->input.on(with([](FailsafeImpl& f, const Message& m) { f.input(m); })));
    offs.push_back(core->pausedChanged.on(with([](FailsafeImpl& f, const std::optional<PauseState>& paused) {
      if (paused) f.stop(FailsafeReason::Paused);
    })));
    offs.push_back(core->reconnecting.on(with([](FailsafeImpl& f) { f.stop(FailsafeReason::Reconnecting); })));
    offs.push_back(core->disconnected.on(with([](FailsafeImpl& f, const std::string&) {
      f.stop(FailsafeReason::Disconnected);
      f.close();
    })));
    offs.push_back(core->left.on(with([](FailsafeImpl& f, const Participant& p) {
      bool theirs;
      {
        std::lock_guard<std::mutex> lock(f.mu_);
        theirs = f.sender_ && *f.sender_ == p.identity;
      }
      if (theirs) f.stop(FailsafeReason::SenderLeft);
    })));
    if (core->orderedState() == ConnectionState::Disconnected) initial = FailsafeReason::Disconnected;
    else if (core->orderedState() == ConnectionState::Reconnecting) initial = FailsafeReason::Reconnecting;
    else if (core->orderedPaused()) initial = FailsafeReason::Paused;
  }

  bool closeNow = false;
  {
    std::lock_guard<std::mutex> lock(mu_);
    started_ = true;
    if (closed_) {
      closeNow = true;  // closed before it started: drop the subscriptions below
    } else {
      offs_ = std::move(offs);
      if (initial) {
        state_ = FailsafeState::Stopped;
        reason_ = initial;
        initialPending_ = initial;
      }
    }
  }
  if (closeNow) {
    for (auto& off : offs) off();
    return;
  }
  if (initial == FailsafeReason::Disconnected) close();
}

bool FailsafeImpl::started() const {
  std::lock_guard<std::mutex> lock(mu_);
  return started_;
}

FailsafeState FailsafeImpl::state() const {
  std::lock_guard<std::mutex> lock(mu_);
  return state_;
}

std::optional<FailsafeReason> FailsafeImpl::reason() const {
  std::lock_guard<std::mutex> lock(mu_);
  return reason_;
}

Off FailsafeImpl::onStop(std::function<void(FailsafeReason)> handler) {
  Off off = stopped_.on(handler);
  std::optional<FailsafeReason> pending;
  {
    std::lock_guard<std::mutex> lock(mu_);
    pending = initialPending_;
  }
  if (!pending) return off;
  // It started stopped: this handler hears that stop once, on the event thread, unless
  // something has happened since.
  std::weak_ptr<FailsafeImpl> weak = weak_from_this();
  auto announce = [weak, handler, reason = *pending] {
    auto self = weak.lock();
    if (!self) return;
    {
      std::lock_guard<std::mutex> lock(self->mu_);
      if (self->initialPending_ != reason) return;
    }
    try {
      handler(reason);
    } catch (...) {
    }
  };
  auto core = core_.lock();
  if (!core || !core->events().post(announce)) announce();  // the connection has ended: say it now
  return off;
}

Off FailsafeImpl::onResume(std::function<void()> handler) { return resumed_.on(std::move(handler)); }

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
  // Nothing moves while the link is down or the room is paused, whatever arrives:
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
    initialPending_.reset();
  }
  if (resume) resumed_.emit();
}

void FailsafeImpl::stop(FailsafeReason reason) {
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (closed_ || state_ == FailsafeState::Stopped) return;
    // Silence and a sender leaving only matter once input has started; the pause and the link always do.
    if ((reason == FailsafeReason::Timeout || reason == FailsafeReason::SenderLeft) && state_ != FailsafeState::Active)
      return;
    clearTimer();
    sender_.reset();
    state_ = FailsafeState::Stopped;
    reason_ = reason;
    initialPending_.reset();
  }
  stopped_.emit(reason);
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
Off Failsafe::onStop(std::function<void(FailsafeReason)> handler) { return impl_->onStop(std::move(handler)); }
Off Failsafe::onResume(std::function<void()> handler) { return impl_->onResume(std::move(handler)); }
void Failsafe::close() { impl_->close(); }

}  // namespace droidhub
