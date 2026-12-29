#include "core.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <random>

#include "failsafe_impl.h"
#include "transport.h"

namespace droidhub::detail {

namespace {

Json parseObject(const std::string& text) {
  if (text.empty()) return nullptr;
  Json doc = Json::parse(text, nullptr, false);
  return doc.is_object() ? doc : Json(nullptr);
}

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

bool sameEstop(const std::optional<Estop>& a, const std::optional<Estop>& b) {
  if (a.has_value() != b.has_value()) return false;
  return !a || (a->at == b->at && a->reason == b->reason);
}

}  // namespace

bool isReservedTopic(const std::string& topic) { return topic.rfind(ReservedTopicPrefix, 0) == 0; }

std::optional<std::vector<std::string>> grantedCan(const std::string& metadata) {
  Json doc = parseObject(metadata);
  if (!doc.is_object()) return std::nullopt;
  auto it = doc.find("can");
  if (it == doc.end() || !it->is_array()) return std::nullopt;
  std::vector<std::string> can;
  for (auto& c : *it)
    if (c.is_string()) can.push_back(c.get<std::string>());
  return can;
}

Participant participantFrom(const std::string& identity, const std::string& name, const std::string& metadata) {
  Participant p;
  p.identity = identity;
  if (!name.empty()) p.name = name;
  p.can = grantedCan(metadata).value_or(std::vector<std::string>{});
  Json doc = parseObject(metadata);
  if (doc.is_object() && doc.contains("camera") && doc["camera"].is_string()) p.video = doc["camera"].get<std::string>();
  return p;
}

std::optional<Estop> estopFrom(const std::string& roomMetadata) {
  Json doc = parseObject(roomMetadata);
  if (!doc.is_object()) return std::nullopt;
  auto state = doc.find("droidhub");
  if (state == doc.end() || !state->is_object()) return std::nullopt;
  auto v = state->find("v");
  if (v != state->end() && !(v->is_number_integer() && v->get<long long>() == RoomStateVersion)) {
    // A room state this SDK can't read: it can't tell whether the room is
    // e-stopped, so it acts as if it is.
    return Estop{"", "This SDK can't read the room's safety state (version " + v->dump() + "): update it."};
  }
  auto estop = state->find("estop");
  if (estop == state->end() || !estop->is_object()) return std::nullopt;
  auto at = estop->find("at");
  if (at == estop->end() || !at->is_string()) return std::nullopt;
  Estop out{at->get<std::string>(), std::nullopt};
  auto reason = estop->find("reason");
  if (reason != estop->end() && reason->is_string()) out.reason = reason->get<std::string>();
  return out;
}

// ------------------------------------------------------------------ Core

Core::Core(const Grant& grant)
    : roomId_(grant.roomId),
      identity_(grant.identity),
      media_(grant.media),
      videoName_(grant.video.value_or("main")),
      can_(grant.can) {}

Core::~Core() { close(); }

std::vector<std::string> Core::can() const {
  std::lock_guard<std::mutex> lock(mu_);
  return can_;
}

bool Core::has(const std::string& capability) const {
  std::lock_guard<std::mutex> lock(mu_);
  return std::find(can_.begin(), can_.end(), capability) != can_.end();
}

ConnectionState Core::state() const {
  std::lock_guard<std::mutex> lock(mu_);
  return state_;
}

std::optional<Estop> Core::estop() const {
  std::lock_guard<std::mutex> lock(mu_);
  return estop_;
}

void Core::requireCapability(const std::string& capability) const {
  if (!has(capability)) throw Error("insufficient_capability", "This connection can't " + capability + ".", 403);
}

// ------------------------------------------------------------------ data

void Core::send(const std::string& topic, const std::vector<std::uint8_t>& payload, const SendOptions& options) {
  // Same order as sendAllowed: the connection, the capability, the e-stop, then the topic.
  if (state() == ConnectionState::Disconnected) throw Error("not_connected", "This connection has ended.");
  requireCapability(capability::DataPublish);
  if (estop()) throw Error("estopped", "The room is e-stopped: nobody can send data until it's cleared.", 409);
  if (isReservedTopic(topic))
    throw Error("invalid_request", std::string("Topics starting with ") + ReservedTopicPrefix + " are reserved.");
  sendAllowed(topic, payload, options);
}

void Core::sendAllowed(const std::string& topic, const std::vector<std::uint8_t>& payload,
                       const SendOptions& options) {
  if (state() == ConnectionState::Disconnected) throw Error("not_connected", "This connection has ended.");
  requireCapability(capability::DataPublish);
  if (estop()) throw Error("estopped", "The room is e-stopped: nobody can send data until it's cleared.", 409);
  if (topic.empty() || topic.size() > MaxTopicLength)
    throw Error("invalid_request", "A topic is 1 to 128 characters.");
  if (payload.size() > MaxPayloadBytes)
    throw Error("payload_too_large",
                "A message is at most 15 KiB; this one is " + std::to_string(payload.size()) + " bytes.", 413);
  if (!transport_) throw Error("not_connected", "This connection has ended.");
  transport_->sendData(topic, payload, options.to.value_or(std::vector<std::string>{}), options.reliable);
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
  events_.post([this, message = std::move(message)] { deliver(message); });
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
    sendAllowed(RpcTopic, std::vector<std::uint8_t>(text.begin(), text.end()), to);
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
      // Only the connection that was called can answer, and only when the media server says it's them.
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
    // The caller is who the media server says sent it, never what the request claims (DATA-4):
    // a request whose sender isn't known yet goes unanswered, and its caller times out.
    if (!message.from || message.from->empty()) return;
    events_.post([this, envelope = std::move(envelope), sender = *message.from] { answer(envelope, sender); });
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
  // Without data.publish (or while e-stopped) there's no way to answer: the caller times out.
  try {
    SendOptions to;
    to.to = std::vector<std::string>{sender};
    sendAllowed(RpcTopic, std::vector<std::uint8_t>(text.begin(), text.end()), to);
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

void Core::ownGrant(const std::string& metadata) {
  auto granted = grantedCan(metadata);
  if (!granted) return;
  {
    std::lock_guard<std::mutex> lock(mu_);
    bool same = granted->size() == can_.size() &&
                std::all_of(granted->begin(), granted->end(),
                            [&](const std::string& c) { return std::find(can_.begin(), can_.end(), c) != can_.end(); });
    if (same) return;
    can_ = *granted;
  }
  events_.post([this, can = *granted] {
    if (transport_) transport_->capabilitiesChanged();
    capabilities.emit(can);
  });
}

void Core::roomMetadata(const std::string& metadata, bool quiet) {
  auto estop = estopFrom(metadata);
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (sameEstop(estop, estop_)) return;
    estop_ = estop;
  }
  events_.post([this, estop, quiet] {
    orderedEstopped_ = estop.has_value();
    if (!quiet) estopChanged.emit(estop);
  });
}

void Core::link(ConnectionState state, const std::string& reason) {
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (state == state_ || state_ == ConnectionState::Disconnected) return;
    state_ = state;
  }
  if (state == ConnectionState::Reconnecting) {
    events_.post([this] {
      orderedState_ = ConnectionState::Reconnecting;
      reconnecting.emit();
    });
  } else if (state == ConnectionState::Connected) {
    events_.post([this] {
      orderedState_ = ConnectionState::Connected;
      reconnected.emit();
    });
  } else {
    failCalls("not_connected", "The connection ended before the answer came.");
    events_.post([this, reason] {
      orderedState_ = ConnectionState::Disconnected;
      disconnected.emit(reason);
    });
  }
}

void Core::participantJoined(Participant p) {
  events_.post([this, p = std::move(p)] { joined.emit(p); });
}
void Core::participantLeft(Participant p) {
  events_.post([this, p = std::move(p)] { left.emit(p); });
}
void Core::participantUpdated(Participant p) {
  events_.post([this, p = std::move(p)] { updated.emit(p); });
}
void Core::videoStream(std::shared_ptr<RemoteVideo> video) {
  events_.post([this, video] { videoStarted.emit(video); });
}
void Core::videoEnded(std::shared_ptr<RemoteVideo> video) {
  events_.post([this, video] { videoStopped.emit(video); });
}
void Core::audioStream(std::shared_ptr<RemoteAudio> audio) {
  events_.post([this, audio] { audioStarted.emit(audio); });
}
void Core::audioEnded(std::shared_ptr<RemoteAudio> audio) {
  events_.post([this, audio] { audioStopped.emit(audio); });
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
