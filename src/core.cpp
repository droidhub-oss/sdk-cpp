#include "core.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <random>

#include "failsafe_impl.h"
#include "media.h"

namespace droidhub::detail {

namespace {

std::string randomId() {
  static thread_local std::mt19937_64 rng{std::random_device{}() ^
                                          static_cast<std::uint64_t>(
                                              std::chrono::steady_clock::now().time_since_epoch().count())};
  static const char* hex = "0123456789abcdef";
  std::string id;
  id.reserve(24);
  for (int i = 0; i < 24; ++i) id += hex[rng() & 15];
  return id;
}

std::string ms(double value) {
  if (std::floor(value) == value) return std::to_string(static_cast<long long>(value));
  std::string s = std::to_string(value);
  s.erase(s.find_last_not_of('0') + 1);
  return s;
}

bool same(const std::optional<PauseState>& a, const std::optional<PauseState>& b) {
  if (a.has_value() != b.has_value()) return false;
  return !a || (a->at == b->at && a->reason == b->reason);
}

bool same(const Participant& a, const Participant& b) {
  return a.identity == b.identity && a.name == b.name && a.can == b.can && a.video == b.video;
}

bool contains(const std::vector<std::string>& list, const std::string& one) {
  return std::find(list.begin(), list.end(), one) != list.end();
}

}  // namespace

bool isReservedTopic(const std::string& topic) { return topic.rfind(ReservedTopicPrefix, 0) == 0; }

// ------------------------------------------------------------------ Core

Core::Core(const Grant& grant)
    : roomId_(grant.roomId),
      identity_(grant.identity),
      settings_(grant.media),
      videoName_(grant.video.value_or("main")),
      can_(grant.can),
      granted_(grant.can) {}

Core::~Core() { close(); }

std::vector<std::string> Core::can() const {
  std::lock_guard<std::mutex> lock(mu_);
  return can_;
}

bool Core::has(const std::string& capability) const {
  std::lock_guard<std::mutex> lock(mu_);
  return contains(can_, capability);
}

ConnectionState Core::state() const {
  std::lock_guard<std::mutex> lock(mu_);
  return state_;
}

std::optional<PauseState> Core::paused() const {
  std::lock_guard<std::mutex> lock(mu_);
  return paused_;
}

std::vector<Participant> Core::participants() const {
  std::lock_guard<std::mutex> lock(mu_);
  std::vector<Participant> out;
  if (roster_)
    for (auto& entry : *roster_) out.push_back(entry.second);
  return out;
}

void Core::requireCapability(const std::string& capability) const {
  if (!has(capability)) throw Error("insufficient_capability", "This connection can't " + capability + ".", 403);
}

// ---------------------------------------------------------------- events

void Core::tell(Dispatcher::Task task, bool message) {
  std::lock_guard<std::mutex> lock(waitingMu_);
  if (!waiting_) {
    events_.post(std::move(task));
  } else if (!message || waiting_->size() < MaxWaitingMessages) {
    waiting_->push_back(std::move(task));
  }
}

void Core::settle() {
  std::lock_guard<std::mutex> lock(waitingMu_);
  if (!waiting_) return;
  for (auto& task : *waiting_) events_.post(std::move(task));
  waiting_.reset();
}

// ------------------------------------------------------------------ data

void Core::send(const std::string& topic, const std::string& payload, bool text, const SendOptions& options) {
  if (isReservedTopic(topic))
    throw Error("invalid_request", std::string("Topics starting with ") + ReservedTopicPrefix + " are reserved.");
  sendAllowed(topic, payload, text, options);
}

void Core::sendAllowed(const std::string& topic, const std::string& payload, bool text, const SendOptions& options) {
  if (state() == ConnectionState::Disconnected || !link_) throw Error("not_connected", "This connection has ended.");
  if (!link_->up()) throw Error("not_connected", "The link to the room is down. It's being restored.");
  requireCapability(capability::DataPublish);
  if (paused()) throw Error("room_paused", "The room is paused: nobody can send data until it's resumed.", 409);
  if (topic.empty() || topic.size() > MaxTopicLength)
    throw Error("invalid_request", "A topic is 1 to 128 characters.");
  if (payload.size() > MaxPayloadBytes)
    throw Error("payload_too_large",
                "A message is at most 15 KiB; this one is " + std::to_string(payload.size()) + " bytes.", 413);
  link_->send(topic, payload, text, options.to, options.reliable);
}

Off Core::onData(const std::string& topic, std::function<void(const Message&)> handler) {
  std::uint64_t id;
  {
    std::lock_guard<std::mutex> lock(handlersMu_);
    id = ++nextHandler_;
    dataHandlers_.push_back({id, topic, std::make_shared<std::function<void(const Message&)>>(std::move(handler))});
  }
  std::weak_ptr<Core> weak = weak_from_this();
  return [weak, id] {
    auto core = weak.lock();
    if (!core) return;
    std::lock_guard<std::mutex> lock(core->handlersMu_);
    auto& list = core->dataHandlers_;
    list.erase(std::remove_if(list.begin(), list.end(), [id](const DataHandler& h) { return h.id == id; }), list.end());
  };
}

void Core::receive(Message message) {
  if (closed_) return;
  if (message.topic == RpcTopic) {
    receiveRpc(message);
    return;
  }
  tell([this, message = std::move(message)] { deliver(message); }, true);
}

void Core::deliver(const Message& message) {
  std::vector<std::shared_ptr<std::function<void(const Message&)>>> exact, every;
  {
    std::lock_guard<std::mutex> lock(handlersMu_);
    for (auto& h : dataHandlers_) {
      if (h.topic == message.topic) exact.push_back(h.fn);
      else if (h.topic == "*") every.push_back(h.fn);
    }
  }
  // Only a handler for that exact topic sees a reserved one: never "*", never a failsafe.
  auto call = [&](const std::shared_ptr<std::function<void(const Message&)>>& fn) {
    try {
      (*fn)(message);
    } catch (...) {
      // One handler that throws doesn't keep the message from the others.
    }
  };
  if (isReservedTopic(message.topic)) {
    for (auto& fn : exact) call(fn);
    return;
  }
  input.emit(message);
  for (auto& fn : exact) call(fn);
  for (auto& fn : every) call(fn);
}

// ------------------------------------------------------------------- RPC

Off Core::handle(const std::string& method, RpcHandler handler) {
  if (method.empty()) throw Error("invalid_request", "Name the method.");
  auto shared = std::make_shared<RpcHandler>(std::move(handler));
  {
    std::lock_guard<std::mutex> lock(handlersMu_);
    rpcHandlers_[method] = shared;
  }
  std::weak_ptr<Core> weak = weak_from_this();
  return [weak, method, shared] {
    auto core = weak.lock();
    if (!core) return;
    std::lock_guard<std::mutex> lock(core->handlersMu_);
    auto it = core->rpcHandlers_.find(method);
    if (it != core->rpcHandlers_.end() && it->second == shared) core->rpcHandlers_.erase(it);
  };
}

std::future<Json> Core::call(const std::string& identity, const std::string& method, const Json& payload,
                             std::optional<double> timeoutMs) {
  auto promise = std::make_shared<std::promise<Json>>();
  auto future = promise->get_future();
  auto fail = [&](const Error& e) {
    promise->set_exception(std::make_exception_ptr(e));
    return std::move(future);
  };
  if (identity.empty()) return fail(Error("invalid_request", "Name the connection to call."));
  if (method.empty()) return fail(Error("invalid_request", "Name the method."));
  double timeout = timeoutMs.value_or(DefaultRpcTimeoutMs);
  if (!std::isfinite(timeout) || timeout < 0)
    return fail(Error("invalid_request", "timeoutMs must be a number of milliseconds, 0 or more."));

  const std::string id = randomId();
  std::string text;
  try {
    text = Json{{"rpc", 1}, {"kind", "req"}, {"id", id}, {"method", method}, {"from", identity_}, {"payload", payload}}
               .dump();
  } catch (const std::exception& e) {
    return fail(Error("invalid_request", std::string("The payload isn't JSON: ") + e.what()));
  }

  {
    std::lock_guard<std::mutex> lock(callsMu_);
    calls_[id] = PendingCall{identity, promise, 0};
  }
  auto timer = timers_.after(timeout, [this, id, identity, method, timeout] {
    std::shared_ptr<std::promise<Json>> expired;
    {
      std::lock_guard<std::mutex> lock(callsMu_);
      auto it = calls_.find(id);
      if (it == calls_.end()) return;
      expired = it->second.promise;
      calls_.erase(it);
    }
    expired->set_exception(std::make_exception_ptr(
        Error("rpc_timeout", identity + " didn't answer " + method + " within " + ms(timeout) + " ms.")));
  });
  {
    std::lock_guard<std::mutex> lock(callsMu_);
    auto it = calls_.find(id);
    if (it != calls_.end()) it->second.timer = timer;
  }
  try {
    SendOptions to;
    to.to = std::vector<std::string>{identity};
    sendAllowed(RpcTopic, text, true, to);
  } catch (...) {
    bool mine = false;
    {
      std::lock_guard<std::mutex> lock(callsMu_);
      mine = calls_.erase(id) > 0;
    }
    timers_.cancel(timer);
    if (mine) promise->set_exception(std::current_exception());
  }
  return future;
}

void Core::receiveRpc(const Message& message) {
  Json envelope = Json::parse(message.bytes.begin(), message.bytes.end(), nullptr, false);
  if (!envelope.is_object()) return;
  auto rpc = envelope.find("rpc");
  if (rpc == envelope.end() || !rpc->is_number_integer() || rpc->get<long long>() != 1) return;
  auto idIt = envelope.find("id");
  if (idIt == envelope.end() || !idIt->is_string()) return;
  const std::string id = idIt->get<std::string>();
  const std::string kind = envelope.contains("kind") && envelope["kind"].is_string() ? envelope["kind"].get<std::string>() : "";

  if (kind == "res") {
    PendingCall call;
    {
      std::lock_guard<std::mutex> lock(callsMu_);
      auto it = calls_.find(id);
      if (it == calls_.end()) return;
      // Only the connection that was called can answer. The relay says who sent it.
      if (!message.from || *message.from != it->second.to) return;
      call = it->second;
      calls_.erase(it);
    }
    timers_.cancel(call.timer);
    auto ok = envelope.find("ok");
    if (ok != envelope.end() && ok->is_boolean() && ok->get<bool>()) {
      call.promise->set_value(envelope.contains("payload") ? envelope["payload"] : Json(nullptr));
    } else {
      Json error = envelope.contains("error") && envelope["error"].is_object() ? envelope["error"] : Json::object();
      std::string code = error.contains("code") && error["code"].is_string() ? error["code"].get<std::string>() : "";
      std::string text =
          error.contains("message") && error["message"].is_string() ? error["message"].get<std::string>() : "";
      call.promise->set_exception(
          std::make_exception_ptr(Error(code.empty() ? "rpc_error" : code, text.empty() ? "The call failed." : text)));
    }
    return;
  }
  if (kind == "req") {
    // The caller is who the relay says sent it, never what the request claims (DATA-4). A server
    // has no connection to answer.
    if (!message.from || message.from->empty()) return;
    tell([this, envelope = std::move(envelope), sender = *message.from] { answer(envelope, sender); }, true);
  }
}

void Core::answer(const Json& request, const std::string& sender) {
  if (sender.empty()) return;
  const Json id = request["id"];
  const std::string method =
      request.contains("method") && request["method"].is_string() ? request["method"].get<std::string>() : "";
  std::shared_ptr<RpcHandler> handler;
  {
    std::lock_guard<std::mutex> lock(handlersMu_);
    auto it = rpcHandlers_.find(method);
    if (it != rpcHandlers_.end()) handler = it->second;
  }
  auto failure = [&](const std::string& code, const std::string& text) {
    return Json{{"rpc", 1}, {"kind", "res"}, {"id", id}, {"ok", false}, {"error", {{"code", code}, {"message", text}}}}
        .dump(-1, ' ', false, Json::error_handler_t::replace);
  };
  std::string text;
  if (!handler) {
    text = failure("rpc_unknown_method", identity_ + " doesn't handle " + method + ".");
  } else {
    try {
      Json result = (*handler)(request.contains("payload") ? request["payload"] : Json(nullptr), RpcContext{sender});
      // Fails here, as the handler's error, when the result can't be encoded.
      text = Json{{"rpc", 1}, {"kind", "res"}, {"id", id}, {"ok", true}, {"payload", result}}.dump();
    } catch (const Error& e) {
      text = failure(e.code(), e.what());
    } catch (const std::exception& e) {
      text = failure("rpc_error", e.what());
    } catch (...) {
      text = failure("rpc_error", "The handler failed.");
    }
  }
  // Without data.publish (or while the room is paused) there's no way to answer: the caller times out.
  SendOptions to;
  to.to = std::vector<std::string>{sender};
  try {
    try {
      sendAllowed(RpcTopic, text, true, to);
    } catch (const Error& e) {
      if (e.code() != "payload_too_large") throw;
      // Say so instead of leaving the caller to its timeout.
      const std::string why = "The answer to " + method + " is too large. " + e.what();
      sendAllowed(RpcTopic, failure(e.code(), why), true, to);
    }
  } catch (...) {
  }
}

void Core::failCalls(const std::string& code, const std::string& message) {
  std::map<std::string, PendingCall> calls;
  {
    std::lock_guard<std::mutex> lock(callsMu_);
    calls.swap(calls_);
  }
  for (auto& entry : calls) {
    timers_.cancel(entry.second.timer);
    entry.second.promise->set_exception(std::make_exception_ptr(Error(code, message)));
  }
}

// ------------------------------------------------------------- the room

void Core::roomIs(const RoomSnapshot& room) {
  std::lock_guard<std::mutex> lock(mu_);
  const bool first = !roster_;
  std::map<std::string, Participant> now;
  for (auto& p : room.participants) now[p.identity] = p;
  if (!first) {
    for (auto& entry : *roster_)
      if (!now.count(entry.first)) tell([this, p = entry.second] { left.emit(p); });
    for (auto& entry : now) {
      auto had = roster_->find(entry.first);
      if (had == roster_->end()) tell([this, p = entry.second] { joined.emit(p); });
      else if (!same(had->second, entry.second)) tell([this, p = entry.second] { updated.emit(p); });
    }
  }
  roster_ = std::move(now);
  if (first) {
    // As it was when it joined: not a change. A failsafe made right after connect() has to know.
    paused_ = room.paused;
    events_.post([this, paused = room.paused.has_value()] { orderedPaused_ = paused; });
  } else {
    pause(room.paused);
  }
  granted_ = room.can;
  settleCan();
}

void Core::participantJoined(const Participant& p) {
  std::lock_guard<std::mutex> lock(mu_);
  if (roster_) (*roster_)[p.identity] = p;
  tell([this, p] { joined.emit(p); });
}

void Core::participantLeft(const Participant& p) {
  std::lock_guard<std::mutex> lock(mu_);
  if (roster_) roster_->erase(p.identity);
  tell([this, p] { left.emit(p); });
}

void Core::participantUpdated(const Participant& p) {
  std::lock_guard<std::mutex> lock(mu_);
  if (roster_) (*roster_)[p.identity] = p;
  tell([this, p] { updated.emit(p); });
}

void Core::setPaused(const std::optional<PauseState>& paused) {
  std::lock_guard<std::mutex> lock(mu_);
  pause(paused);
}

void Core::pause(const std::optional<PauseState>& paused) {
  if (same(paused, paused_)) return;
  paused_ = paused;
  tell([this, paused] {
    orderedPaused_ = paused.has_value();
    pausedChanged.emit(paused);
  });
}

void Core::refused(Refusal refusal) {
  tell([this, refusal = std::move(refusal)] { refusals.emit(refusal); });
}

// --------------------------------------------------------- capabilities

void Core::granted(const std::vector<std::string>& can) {
  std::lock_guard<std::mutex> lock(mu_);
  granted_ = can;
  settleCan();
}

void Core::mediaAllows(const std::optional<std::vector<std::string>>& can) {
  std::lock_guard<std::mutex> lock(mu_);
  mediaCan_ = can;
  settleCan();
}

void Core::settleCan() {
  std::vector<std::string> can;
  for (auto& c : granted_)
    if (c == capability::DataPublish || !mediaCan_ || contains(*mediaCan_, c)) can.push_back(c);
  const bool unchanged =
      can.size() == can_.size() && std::all_of(can.begin(), can.end(), [&](auto& c) { return contains(can_, c); });
  if (unchanged) return;
  can_ = can;
  tell([this, can = std::move(can)] {
    if (media_) media_->capabilitiesChanged();
    capabilities.emit(can);
  });
}

// ------------------------------------------------------------- the link

void Core::linkState(Half half, ConnectionState state) {
  std::lock_guard<std::mutex> lock(mu_);
  if (state_ == ConnectionState::Disconnected) return;
  (half == Half::Data ? dataDown_ : mediaDown_) = state != ConnectionState::Connected;
  const auto now = dataDown_ || mediaDown_ ? ConnectionState::Reconnecting : ConnectionState::Connected;
  if (now == state_) return;
  state_ = now;
  tell([this, now] {
    orderedState_ = now;
    if (now == ConnectionState::Connected) reconnected.emit();
    else reconnecting.emit();
  });
}

void Core::end(const std::string& reason) {
  std::function<void()> release;
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (state_ == ConnectionState::Disconnected) return;
    state_ = ConnectionState::Disconnected;
    release = release_;
    tell([this, reason] {
      orderedState_ = ConnectionState::Disconnected;
      disconnected.emit(reason);
    });
  }
  failCalls("not_connected", "The connection ended before the answer came.");
  // After what's kept back for the app: letting go can take seconds.
  if (release) timers_.after(SettleMs, std::move(release));
}

void Core::onEnd(std::function<void()> release) {
  std::lock_guard<std::mutex> lock(mu_);
  release_ = std::move(release);
  if (state_ == ConnectionState::Disconnected) timers_.post(release_);  // it ended first
}

// ---------------------------------------------------------------- media

void Core::videoStream(std::shared_ptr<RemoteVideo> video) {
  tell([this, video] { videoStarted.emit(video); });
}
void Core::videoEnded(std::shared_ptr<RemoteVideo> video) {
  tell([this, video] { videoStopped.emit(video); });
}
void Core::audioStream(std::shared_ptr<RemoteAudio> audio) {
  tell([this, audio] { audioStarted.emit(audio); });
}
void Core::audioEnded(std::shared_ptr<RemoteAudio> audio) {
  tell([this, audio] { audioStopped.emit(audio); });
}

Failsafe Core::failsafe(const FailsafeOptions& options) {
  auto impl = std::make_shared<FailsafeImpl>(shared_from_this(), options);
  {
    std::lock_guard<std::mutex> lock(failsafesMu_);
    failsafes_.push_back(impl);
  }
  // Start on the event thread, between events: it reads the state as of the events
  // handled so far and subscribes before the next one.
  if (events_.onThread()) {
    impl->start();
  } else {
    auto done = std::make_shared<std::promise<void>>();
    auto started = done->get_future();
    if (events_.post([impl, done] {
          impl->start();
          done->set_value();
        }))
      started.wait();
    if (!impl->started()) impl->start();  // the connection ended first
  }
  return Failsafe(impl);
}

void Core::close() {
  if (closed_.exchange(true)) return;
  settle();
  failCalls("not_connected", "The connection ended before the answer came.");
  // Let what's queued (the disconnected event, a failsafe's stop) reach the app first.
  if (!events_.onThread()) {
    auto done = std::make_shared<std::promise<void>>();
    auto finished = done->get_future();
    if (events_.post([done] { done->set_value(); })) finished.wait_for(std::chrono::seconds(2));
  }
  events_.stop();
  timers_.stop();
  std::vector<std::shared_ptr<FailsafeImpl>> failsafes;
  {
    std::lock_guard<std::mutex> lock(failsafesMu_);
    failsafes.swap(failsafes_);
  }
  for (auto& f : failsafes) f->close();
}

}  // namespace droidhub::detail
