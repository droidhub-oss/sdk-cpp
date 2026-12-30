#include "link.h"

#ifndef _WIN32
#include <csignal>
#endif

#include <algorithm>
#include <chrono>
#include <cmath>
#include <random>

#include "encoding.h"
#include "http.h"

namespace droidhub::detail {

namespace {

using Clock = std::chrono::steady_clock;
using Ms = std::chrono::milliseconds;

/** With more than this waiting to go out, only the newest lossy message per topic is kept. */
constexpr std::size_t MaxLossyBytes = 16 * 1024;
/** With more than this waiting, sending waits too. */
constexpr std::size_t MaxWaitingBytes = 1024 * 1024;

const char* const LinkDown = "The link to the room is down. It's being restored.";

/** Why it ended for good; anything else (a ticket that ran out) is the network. */
std::string reasonFor(const std::string& code) {
  if (code == "superseded" || code == "removed" || code == "room_closed") return code;
  if (code == "revoked") return "removed";
  return "network";
}

/** The relay lets go of a connection with these, and expects it back. */
bool comesBack(const std::string& code) {
  return code == "shutting_down" || code == "unavailable" || code == "too_slow";
}

/** Refusals to join that say more than "couldn't join". */
bool passedOn(const std::string& code) {
  return code == "room_full" || code == "too_many_rooms" || code == "too_many_connections" ||
         code == "unsupported_version";
}

std::string textOf(const Json& doc, const char* name) {
  auto it = doc.find(name);
  return it != doc.end() && it->is_string() ? it->get<std::string>() : std::string();
}

std::optional<std::string> maybe(const Json& doc, const char* name) {
  auto it = doc.find(name);
  return it != doc.end() && it->is_string() ? std::optional<std::string>(it->get<std::string>()) : std::nullopt;
}

Participant participantOf(const Json& doc) {
  return Participant{doc.at("identity").get<std::string>(), maybe(doc, "name"),
                     doc.at("can").get<std::vector<std::string>>(), maybe(doc, "video")};
}

std::optional<PauseState> pauseOf(const Json& frame) {
  auto it = frame.find("paused");
  if (it == frame.end() || !it->is_object()) return std::nullopt;
  return PauseState{textOf(*it, "at"), maybe(*it, "reason")};
}

}  // namespace

std::string dataFrame(const std::string& topic, const std::string& payload, bool text,
                      const std::optional<std::vector<std::string>>& to, bool reliable) {
  try {
    std::string body;
    if (text) {
      try {
        // Its JSON escapes can make text longer than base64 would be.
        const std::string quoted = Json(payload).dump();
        if (quoted.size() <= std::max<std::size_t>((payload.size() + 2) / 3 * 4, 64)) body = "\"text\":" + quoted;
      } catch (const Json::exception&) {
        // Not UTF-8: bytes, then.
      }
    }
    if (body.empty()) body = "\"b64\":\"" + base64(payload) + "\"";
    std::string frame = "{\"t\":\"data\",\"topic\":" + Json(topic).dump() + "," + body +
                        ",\"reliable\":" + (reliable ? "true" : "false");
    if (to) frame += ",\"to\":" + Json(*to).dump();
    return frame + "}";
  } catch (const Json::exception&) {
    throw Error("invalid_request", "Topics and identities are UTF-8 text.");
  }
}

/** The relay ended the connection for good. */
struct DataLink::Ended {
  std::string reason;
  /** What connect() fails with, when it was still joining. */
  Error joinError;
};

DataLink::DataLink(std::string url, std::string token, Core& core, LinkTimes times)
    : url_(std::move(url)), token_(std::move(token)), core_(core), times_(times) {}

DataLink::~DataLink() { close(); }

std::future<void> DataLink::open() {
  auto joined = joined_.get_future();
  thread_ = std::thread([this] { run(); });
  return joined;
}

bool DataLink::up() const {
  std::lock_guard<std::mutex> lock(mu_);
  return phase_ == Phase::Connected && !roomLost_;
}

// --------------------------------------------------------------- sending

void DataLink::send(const std::string& topic, const std::string& payload, bool text,
                    const std::optional<std::vector<std::string>>& to, bool reliable) {
  std::string frame = dataFrame(topic, payload, text, to, reliable);
  {
    std::unique_lock<std::mutex> lock(mu_);
    const auto open = [this] { return phase_ == Phase::Connected && !roomLost_ && !leaving_; };
    if (!open()) throw Error("not_connected", LinkDown);
    if (!reliable && waiting_ > MaxLossyBytes) {
      // The link is behind: what's newest is all that will matter once it catches up.
      Key key{topic, to.value_or(std::vector<std::string>{})};
      held_.remove_if([&](const auto& one) { return one.first == key; });
      held_.emplace_back(std::move(key), std::move(frame));
      return;
    }
    changed_.wait(lock, [&] { return waiting_ <= MaxWaitingBytes || !open(); });
    if (!open()) throw Error("not_connected", LinkDown);
    release();  // what was sent before this goes first
    waiting_ += frame.size();
    out_.push_back(std::move(frame));
  }
  waiter_.wake();
}

/** Put what's held in line. With mu_ held. */
void DataLink::release() {
  for (auto& one : held_) {
    waiting_ += one.second.size();
    out_.push_back(std::move(one.second));
  }
  held_.clear();
}

/** Hand the WebSocket the next messages once the last ones are out. */
void DataLink::refill(WebSocket& ws) {
  bool moved = false;
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (ws.unsent() == 0 && sending_ > 0) {
      waiting_ -= sending_;
      sending_ = 0;
      moved = true;
    }
    if (waiting_ <= MaxLossyBytes) release();
    while (ws.unsent() < MaxLossyBytes && !out_.empty()) {
      sending_ += out_.front().size();
      ws.queue(out_.front());
      out_.pop_front();
    }
  }
  if (moved) changed_.notify_all();
}

// -------------------------------------------------------------- the link

void DataLink::close() {
  {
    std::lock_guard<std::mutex> lock(mu_);
    leaving_ = true;
  }
  changed_.notify_all();
  waiter_.wake();
  if (thread_.joinable()) thread_.join();
}

void DataLink::run() {
#ifndef _WIN32
  // Writing to a connection the other side has closed can raise SIGPIPE, which would end the whole app.
  sigset_t pipe;
  sigemptyset(&pipe);
  sigaddset(&pipe, SIGPIPE);
  pthread_sigmask(SIG_BLOCK, &pipe, nullptr);
#endif
  std::mt19937 rng{std::random_device{}()};
  std::uniform_real_distribution<double> jitter(0.5, 1.0);
  auto deadline = Clock::now() + times_.join;  // when to stop trying: to join at first, to come back after a drop
  int tries = 0;
  std::string why = "the data connection didn't open";
  for (;;) {
    try {
      session();
    } catch (const Ended& ended) {
      return end(ended.reason, ended.joinError);
    } catch (const BadAddress& e) {
      return end("network", Error("connect_failed", std::string("Couldn't join the room: ") + e.what()));
    } catch (const std::exception& e) {
      why = e.what();  // the connection failed, or a frame made no sense: a new one is the best there is
    }
    bool dropped = false, left = false;
    {
      std::lock_guard<std::mutex> lock(mu_);
      out_.clear();
      held_.clear();
      waiting_ = sending_ = 0;
      roomLost_ = false;
      left = leaving_;
      dropped = phase_ == Phase::Connected;
      if (dropped) phase_ = Phase::Reconnecting;
    }
    changed_.notify_all();
    if (left) return end("client", Error("connect_failed", "The connection was closed while joining."));
    if (dropped) {
      deadline = Clock::now() + times_.comeBack;
      tries = 0;
      core_.linkState(Half::Data, ConnectionState::Reconnecting);
    }
    if (Clock::now() >= deadline)
      return end("network", Error("connect_failed", "Couldn't join the room: " + why));
    const double ms = std::min<double>(static_cast<double>(times_.retry.count()) * std::pow(2.0, tries++),
                                       static_cast<double>(times_.maxRetry.count())) *
                      jitter(rng);
    std::unique_lock<std::mutex> lock(mu_);
    if (changed_.wait_for(lock, std::chrono::duration<double, std::milli>(ms), [this] { return leaving_; })) {
      lock.unlock();
      return end("client", Error("connect_failed", "The connection was closed while joining."));
    }
  }
}

void DataLink::session() {
  WebSocket ws(url_, waiter_, times_.silence, [this] {
    std::lock_guard<std::mutex> lock(mu_);
    return leaving_;
  });
  Json hello{{"t", "hello"}, {"v", 2}, {"sdk", SdkHeader}};
  if (ticket_.empty()) hello["token"] = token_;
  else hello["ticket"] = ticket_;
  ws.queue(hello.dump());

  bool goodbye = false;
  auto leaveBy = Clock::time_point::max();
  std::string text;
  for (;;) {
    while (ws.receive(text))
      if (!goodbye && !take(text)) return;
    refill(ws);
    if (!goodbye) {
      std::lock_guard<std::mutex> lock(mu_);
      if (leaving_) {
        // What was sent goes first, then the goodbye. The relay closes the connection once it has read it.
        if (phase_ != Phase::Connected) return;
        release();
        for (auto& one : out_) ws.queue(one);
        out_.clear();
        ws.queue("{\"t\":\"leave\"}");
        ws.queueClose();
        goodbye = true;
        leaveBy = Clock::now() + times_.goodbye;
      }
    }
    const auto until = std::min(ws.heard() + times_.silence, leaveBy);
    const auto left = std::chrono::ceil<Ms>(until - Clock::now());
    if (left.count() <= 0) {
      if (goodbye) return;
      throw WebSocketError("nothing was heard from the server");
    }
    ws.wait(left);
  }
}

bool DataLink::take(const std::string& text) {
  const Json f = Json::parse(text);
  const std::string kind = textOf(f, "t");
  if (kind == "data") {
    Message m;
    m.topic = f.at("topic").get<std::string>();
    m.from = maybe(f, "from");
    auto plain = f.find("text");
    const std::string bytes = plain != f.end() && plain->is_string() ? plain->get<std::string>()
                                                                    : fromBase64(textOf(f, "b64"));
    m.bytes.assign(bytes.begin(), bytes.end());
    core_.receive(std::move(m));
  } else if (kind == "ready") {
    ready(f);
  } else if (kind == "joined") {
    core_.participantJoined(participantOf(f.at("participant")));
  } else if (kind == "left") {
    core_.participantLeft(participantOf(f.at("participant")));
  } else if (kind == "updated") {
    core_.participantUpdated(participantOf(f.at("participant")));
  } else if (kind == "can") {
    core_.granted(f.at("can").get<std::vector<std::string>>());
  } else if (kind == "paused") {
    core_.setPaused(pauseOf(f));
  } else if (kind == "link") {
    const bool lost = textOf(f, "state") != "connected";
    {
      std::lock_guard<std::mutex> lock(mu_);
      roomLost_ = lost;
    }
    changed_.notify_all();
    core_.linkState(Half::Data, lost ? ConnectionState::Reconnecting : ConnectionState::Connected);
  } else if (kind == "refused") {
    core_.refused(Refusal{textOf(f, "topic"), Error(textOf(f, "code"), textOf(f, "message"))});
  } else if (kind == "error") {
    const std::string code = textOf(f, "code");
    // Still joining, the relay may take the same grant in a moment: a refusal here doesn't use it up.
    if (comesBack(code)) return false;
    auto retry = f.find("retry");
    throw Ended{reasonFor(code),
                Error(passedOn(code) ? code : "connect_failed", textOf(f, "message"), 0,
                      retry != f.end() && retry->is_number() ? std::optional<double>(retry->get<double>())
                                                             : std::nullopt)};
  }
  return true;
}

void DataLink::ready(const Json& f) {
  RoomSnapshot room;
  room.can = f.at("can").get<std::vector<std::string>>();
  room.paused = pauseOf(f);
  for (auto& p : f.at("participants")) room.participants.push_back(participantOf(p));
  ticket_ = f.at("ticket").get<std::string>();
  bool back = false;
  // The room first: a message sent as soon as it's connected is checked against what this said.
  core_.roomIs(room);
  {
    std::lock_guard<std::mutex> lock(mu_);
    back = phase_ == Phase::Reconnecting;
    phase_ = Phase::Connected;
    roomLost_ = false;
  }
  if (back) core_.linkState(Half::Data, ConnectionState::Connected);
  if (!everJoined_) {
    everJoined_ = true;
    joined_.set_value();
  }
}

void DataLink::end(const std::string& reason, const Error& joinError) {
  {
    std::lock_guard<std::mutex> lock(mu_);
    phase_ = Phase::Ended;
  }
  changed_.notify_all();
  if (everJoined_) core_.end(reason);
  else joined_.set_exception(std::make_exception_ptr(joinError));
}

}  // namespace droidhub::detail
