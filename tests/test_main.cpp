// Unit tests: everything but video and audio over LiveKit, which a fake
// replaces. Two connections with fake links can be wired together so data and
// RPC go both ways; tests/link_test.cpp has the real link.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <thread>

#include "connect.h"
#include "core.h"
#include "droidhub/droidhub.h"
#include "http.h"
#include "media.h"
#include "media_plan.h"

using namespace droidhub;
using namespace std::chrono_literals;

namespace droidhub::detail {
std::unique_ptr<Media> joinLiveKit(const Grant&, const std::shared_ptr<Core>&) {
  throw Error("unsupported", "No LiveKit in the unit tests.");
}
void shutdownLiveKit() {}
}  // namespace droidhub::detail

namespace {

template <typename Pred>
bool waitFor(Pred pred, std::chrono::milliseconds timeout = 2000ms) {
  auto until = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < until) {
    if (pred()) return true;
    std::this_thread::sleep_for(2ms);
  }
  return pred();
}

struct Sent {
  std::string topic;
  std::string text;
  std::vector<std::string> to;
  bool reliable;
};

class FakeLink : public detail::Link {
 public:
  explicit FakeLink(std::string identity) : identity_(std::move(identity)) {}

  bool up() const override { return !down; }
  void send(const std::string& topic, const std::string& payload, bool,
            const std::optional<std::vector<std::string>>& to, bool reliable) override {
    const auto only = to.value_or(std::vector<std::string>{});
    {
      std::lock_guard<std::mutex> lock(mu);
      sent.push_back({topic, payload, only, reliable});
    }
    if (drop) return;
    if (auto peer = peerCore.lock()) {
      if (to && std::find(only.begin(), only.end(), peer->identity()) == only.end()) return;
      Message m;
      m.topic = topic;
      m.from = spoofFrom ? *spoofFrom : identity_;
      m.bytes.assign(payload.begin(), payload.end());
      peer->receive(m);
    }
  }
  void close() override {
    if (onLeave) onLeave();
    closed = true;
  }

  std::vector<Sent> sentCopy() {
    std::lock_guard<std::mutex> lock(mu);
    return sent;
  }

  std::string identity_;
  std::weak_ptr<detail::Core> peerCore;
  std::optional<std::string> spoofFrom;
  std::function<void()> onLeave;
  std::atomic<bool> drop{false};
  std::atomic<bool> down{false};
  std::atomic<bool> closed{false};
  std::mutex mu;
  std::vector<Sent> sent;
};

class FakeMedia : public detail::Media {
 public:
  std::vector<std::shared_ptr<RemoteVideo>> videos() const override { return {}; }
  std::vector<std::shared_ptr<RemoteAudio>> sounds() const override { return {}; }
  std::shared_ptr<LocalVideo> publishVideo(const FrameSource&, const detail::VideoPlan&, const std::string&) override {
    throw Error("unsupported", "fake");
  }
  std::shared_ptr<LocalEncodedVideo> publishEncoded(const EncodedSource&, const detail::VideoPlan&,
                                                    const std::string&) override {
    throw Error("unsupported", "fake");
  }
  std::shared_ptr<LocalAudio> publishAudio(const AudioFormat&, const detail::AudioPlan&) override {
    throw Error("unsupported", "fake");
  }
  void capabilitiesChanged() override { ++changes; }
  void disconnect() override { disconnected = true; }

  std::atomic<int> changes{0};
  std::atomic<bool> disconnected{false};
};

Grant grantFor(const std::string& identity, std::vector<std::string> can = {"data.publish"}) {
  Grant g;
  g.dataKind = "websocket";
  g.transportKind = "livekit";
  g.roomId = "room_1";
  g.identity = identity;
  g.can = std::move(can);
  return g;
}

struct Side {
  std::shared_ptr<detail::Core> core;
  FakeLink* link;
  FakeMedia* media;
  std::unique_ptr<Connection> conn;
};

/** A connection that has joined. */
Side make(const std::string& identity, std::vector<std::string> can = {"data.publish"},
          std::optional<PauseState> paused = std::nullopt) {
  auto core = std::make_shared<detail::Core>(grantFor(identity, can));
  auto link = std::make_unique<FakeLink>(identity);
  auto media = std::make_unique<FakeMedia>();
  FakeLink* rawLink = link.get();
  FakeMedia* rawMedia = media.get();
  auto conn = std::make_unique<Connection>(core, std::move(link), std::move(media));
  core->roomIs({can, paused, {}});
  core->settle();
  return {core, rawLink, rawMedia, std::move(conn)};
}

void wire(Side& a, Side& b) {
  a.link->peerCore = b.core;
  b.link->peerCore = a.core;
}

Message msg(const std::string& topic, const std::string& text, std::optional<std::string> from = "pilot") {
  Message m;
  m.topic = topic;
  m.from = std::move(from);
  m.bytes.assign(text.begin(), text.end());
  return m;
}

const PauseState Held{"2026-12-29T10:00:00Z", "test"};

Participant person(const std::string& identity, std::optional<std::string> name = std::nullopt) {
  return Participant{identity, std::move(name), {"data.publish"}, std::nullopt};
}

template <typename F>
std::string codeOf(F fn) {
  try {
    fn();
  } catch (const Error& e) {
    return e.code();
  }
  return "";
}

}  // namespace

// ------------------------------------------------------------------- keys

TEST_CASE("AUTH-1: a key is trimmed and must be a DroidHub key") {
  CHECK(codeOf([] { DroidHub dh("foo"); }) == "invalid_key");
  CHECK(codeOf([] { DroidHub dh(""); }) == "invalid_key");
  CHECK(codeOf([] { DroidHub dh(static_cast<const char*>(nullptr)); }) == "invalid_key");
  CHECK(codeOf([] { DroidHub dh(" dh_sk_abc\n"); }) == "");
  CHECK(codeOf([] { DroidHub dh("dh_api_abc"); }) == "");
}

TEST_CASE("path segments are escaped like encodeURIComponent") {
  CHECK(detail::seg("room_1") == "room_1");
  CHECK(detail::seg("a b/c?") == "a%20b%2Fc%3F");
  CHECK(detail::seg("it's(ok)!~*") == "it's(ok)!~*");
}

// ------------------------------------------------------- HTTP

namespace {

// An HTTP server on 127.0.0.1 for the client's own requests. It records each
// request's head and answers with `reply`, or never when `reply` is empty.
class LocalServer {
 public:
  explicit LocalServer(std::string reply) : reply_(std::move(reply)) {
    fd_ = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    REQUIRE(bind(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof addr) == 0);
    REQUIRE(::listen(fd_, 8) == 0);
    socklen_t len = sizeof addr;
    getsockname(fd_, reinterpret_cast<sockaddr*>(&addr), &len);
    port_ = ntohs(addr.sin_port);
    thread_ = std::thread([this] { run(); });
  }
  ~LocalServer() {
    stop_ = true;
    thread_.join();
    for (int c : held_) close(c);
    close(fd_);
  }
  std::string url() const { return "http://127.0.0.1:" + std::to_string(port_); }
  std::vector<std::string> requests() {
    std::lock_guard<std::mutex> lock(mu_);
    return requests_;
  }

 private:
  void run() {
    while (!stop_) {
      pollfd p{fd_, POLLIN, 0};
      if (poll(&p, 1, 10) <= 0) continue;
      int c = accept(fd_, nullptr, nullptr);
      if (c < 0) continue;
#ifdef SO_NOSIGPIPE
      int one = 1;
      setsockopt(c, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
      std::string head;
      char buf[4096];
      while (head.find("\r\n\r\n") == std::string::npos && !stop_) {
        pollfd q{c, POLLIN, 0};
        if (poll(&q, 1, 10) <= 0) continue;
        ssize_t n = recv(c, buf, sizeof buf, 0);
        if (n <= 0) break;
        head.append(buf, static_cast<size_t>(n));
      }
      {
        std::lock_guard<std::mutex> lock(mu_);
        requests_.push_back(head);
      }
      if (reply_.empty()) {
        held_.push_back(c);  // never answered
        continue;
      }
#ifdef MSG_NOSIGNAL
      send(c, reply_.data(), reply_.size(), MSG_NOSIGNAL);
#else
      send(c, reply_.data(), reply_.size(), 0);
#endif
      close(c);
    }
  }

  std::string reply_;
  int fd_ = -1;
  int port_ = 0;
  std::atomic<bool> stop_{false};
  std::thread thread_;
  std::mutex mu_;
  std::vector<std::string> requests_;
  std::vector<int> held_;
};

std::string reply(const std::string& body) {
  return "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nConnection: close\r\nContent-Length: " +
         std::to_string(body.size()) + "\r\n\r\n" + body;
}

ClientOptions at(const LocalServer& server, double timeoutSeconds = 60, int maxRetries = 2) {
  ClientOptions o;
  o.baseUrl = server.url();
  o.timeoutSeconds = timeoutSeconds;
  o.maxRetries = maxRetries;
  return o;
}

}  // namespace

TEST_CASE("VER-2: every request names the SDK in DroidHub-SDK") {
  LocalServer server(reply(R"({"rooms":[],"room":{"id":"room_1"}})"));
  DroidHub dh("dh_api_test", at(server));
  dh.listRooms();
  dh.createRoom("Lab");
  auto requests = server.requests();
  REQUIRE(requests.size() == 2);
  for (const auto& head : requests) CHECK(head.find("\r\nDroidHub-SDK: cpp/" DROIDHUB_VERSION "\r\n") != std::string::npos);
}

TEST_CASE("ERR-6: a request with no answer times out as network_error; only reads retry it") {
  LocalServer server("");
  auto started = std::chrono::steady_clock::now();
  try {
    DroidHub("dh_api_test", at(server, 0.1, 0)).listRooms();
    FAIL("no timeout");
  } catch (const Error& e) {
    CHECK(e.code() == "network_error");
    CHECK(e.status() == 0);
  }
  CHECK(std::chrono::steady_clock::now() - started < 2s);
  CHECK(server.requests().size() == 1);

  try {
    DroidHub("dh_api_test", at(server, 0.1)).listRooms();
  } catch (const Error& e) {
    CHECK(e.code() == "network_error");
  }
  CHECK(server.requests().size() == 1 + 3);  // a read: two retries
  try {
    DroidHub("dh_api_test", at(server, 0.1)).createRoom("Lab");
  } catch (const Error& e) {
    CHECK(e.code() == "network_error");
  }
  CHECK(server.requests().size() == 1 + 3 + 1);  // a write: none

  ClientOptions negative;
  negative.timeoutSeconds = -1;
  CHECK_THROWS_WITH_AS(DroidHub("dh_api_test", negative), doctest::Contains("timeoutSeconds"), Error);
  CHECK(ClientOptions{}.timeoutSeconds == 60);
}

TEST_CASE("ERR-6: timeoutSeconds 0 sets no limit") {
  LocalServer server(reply(R"({"rooms":[]})"));
  CHECK(DroidHub("dh_api_test", at(server, 0)).listRooms().empty());
}

// ------------------------------------------------------- the room's state

TEST_CASE("what the media server's metadata says") {
  CHECK_FALSE(detail::grantedCan(""));
  CHECK_FALSE(detail::grantedCan(R"({"camera":"front"})"));
  CHECK(*detail::grantedCan(R"({"can":["data.publish",3,"video.publish"]})") ==
        std::vector<std::string>{"data.publish", "video.publish"});
  CHECK_FALSE(detail::videoNameFrom("not json"));
  CHECK_FALSE(detail::videoNameFrom(R"({"camera":7})"));
  CHECK(detail::videoNameFrom(R"({"camera":"front"})") == "front");
}

TEST_CASE("CAP-1: a capability counts once both halves allow it, announced once per change") {
  auto a = make("rover");
  std::atomic<int> events{0};
  std::vector<std::string> last;
  std::mutex mu;
  a.conn->onCapabilities([&](const std::vector<std::string>& can) {
    std::lock_guard<std::mutex> lock(mu);
    last = can;
    ++events;
  });
  a.core->mediaAllows(std::vector<std::string>{});  // data.publish doesn't depend on the media server
  a.core->granted({"data.publish"});                // same: nothing
  a.core->granted({"data.publish", "video.publish"});
  std::this_thread::sleep_for(20ms);
  CHECK(events == 0);  // the media server hasn't caught up
  a.core->mediaAllows(std::vector<std::string>{"video.publish"});
  a.core->granted({"video.publish", "data.publish"});  // same set: nothing
  CHECK(waitFor([&] { return events == 1; }));
  std::this_thread::sleep_for(20ms);
  CHECK(events == 1);
  CHECK(a.media->changes == 1);  // subscriptions follow
  CHECK(a.conn->can().size() == 2);
  a.core->mediaAllows(std::nullopt);  // it doesn't say: nothing
  a.core->granted({"data.publish"});  // taken away: at once
  CHECK(waitFor([&] { return events == 2; }));
  CHECK(a.conn->can() == std::vector<std::string>{"data.publish"});
}

TEST_CASE("a pause is an event; the room's state at join isn't") {
  auto a = make("rover", {"data.publish"}, Held);
  std::atomic<int> paused{0}, resumed{0};
  a.conn->onPaused([&](const std::optional<PauseState>& p) { p ? ++paused : ++resumed; });
  std::this_thread::sleep_for(20ms);
  CHECK(paused == 0);
  REQUIRE(a.conn->paused());
  CHECK(a.conn->paused()->reason == "test");
  a.core->setPaused(std::nullopt);
  a.core->setPaused(std::nullopt);  // no change
  a.core->setPaused(Held);
  CHECK(waitFor([&] { return resumed == 1 && paused == 1; }));
}

TEST_CASE("who's there: kept up to date, and what changed during a drop is announced") {
  auto a = make("rover");
  std::mutex mu;
  std::vector<std::string> seen;
  auto note = [&](const char* what) {
    return [&, what](const Participant& p) {
      std::lock_guard<std::mutex> lock(mu);
      seen.push_back(std::string(what) + " " + p.identity);
    };
  };
  a.conn->onParticipantJoined(note("joined"));
  a.conn->onParticipantLeft(note("left"));
  a.conn->onParticipantUpdated(note("updated"));
  auto got = [&](std::vector<std::string> want) {
    return waitFor([&] {
      std::lock_guard<std::mutex> lock(mu);
      return seen == want;
    });
  };
  a.core->participantJoined(person("pilot"));
  a.core->participantJoined(person("viewer"));
  a.core->participantUpdated(person("viewer", "Vi"));
  CHECK(got({"joined pilot", "joined viewer", "updated viewer"}));
  CHECK(a.conn->participants().size() == 2);
  a.core->roomIs({{"data.publish"}, std::nullopt, {person("viewer", "Viewer"), person("second")}});
  CHECK(got({"joined pilot", "joined viewer", "updated viewer", "left pilot", "joined second", "updated viewer"}));
  CHECK(a.conn->participants().size() == 2);
}

TEST_CASE("what arrived before the app could listen is handed over in order") {
  auto core = std::make_shared<detail::Core>(grantFor("rover"));
  Connection conn(core, std::make_unique<FakeLink>("rover"), std::make_unique<FakeMedia>());
  core->roomIs({{"data.publish"}, std::nullopt, {person("pilot")}});
  core->receive(msg("drive", "1"));
  core->participantLeft(person("pilot"));
  core->start();
  // connect() has returned: a handler and a failsafe added now miss nothing.
  FailsafeOptions noTimer;
  noTimer.timeoutMs = 0;
  auto failsafe = conn.failsafe(noTimer);
  std::atomic<int> drives{0};
  conn.data.on("drive", [&](const Message&) { ++drives; });
  CHECK(waitFor([&] { return failsafe.state() == FailsafeState::Stopped; }));
  CHECK((failsafe.reason() == FailsafeReason::SenderLeft));
  CHECK(drives == 1);
  CHECK(conn.participants().empty());
}

// ------------------------------------------------------------------- data

TEST_CASE("DATA-5: sending refuses in order: ended, link, capability, pause, then topic and size") {
  SUBCASE("capability") {
    auto a = make("viewer", {"video.receive"});
    auto err = codeOf([&] { a.conn->data.send("drive", "x"); });
    CHECK(err == "insufficient_capability");
    try {
      a.conn->data.send("drive", "x");
    } catch (const Error& e) {
      CHECK(e.status() == 403);
    }
    CHECK(a.link->sentCopy().empty());
  }
  SUBCASE("the pause before the topic") {
    auto a = make("rover", {"data.publish"}, Held);
    CHECK(codeOf([&] { a.conn->data.send("dh.x", "x"); }) == "invalid_request");  // reserved, whatever the room's state
    CHECK(codeOf([&] { a.conn->data.send("", "x"); }) == "room_paused");
    CHECK(codeOf([&] { a.conn->data.send("drive", "x"); }) == "room_paused");
  }
  SUBCASE("the link before the capability") {
    auto a = make("viewer", {"video.receive"});
    a.link->down = true;
    CHECK(codeOf([&] { a.conn->data.send("drive", "x"); }) == "not_connected");
  }
  SUBCASE("topics and sizes") {
    auto a = make("rover");
    CHECK(codeOf([&] { a.conn->data.send("dh.hb", "x"); }) == "invalid_request");
    CHECK(codeOf([&] { a.conn->data.send("", "x"); }) == "invalid_request");
    CHECK(codeOf([&] { a.conn->data.send(std::string(129, 't'), "x"); }) == "invalid_request");
    CHECK(codeOf([&] { a.conn->data.send(std::string(128, 't'), "x"); }) == "");
    CHECK(codeOf([&] { a.conn->data.send("big", std::string(15 * 1024 + 1, 'x')); }) == "payload_too_large");
    CHECK(codeOf([&] { a.conn->data.send("big", std::string(15 * 1024, 'x')); }) == "");
    CHECK(a.link->sentCopy().size() == 2);
  }
  SUBCASE("ended") {
    auto a = make("rover");
    a.conn->disconnect();
    CHECK(codeOf([&] { a.conn->data.send("drive", "x"); }) == "not_connected");
  }
}

TEST_CASE("DATA-1: options reach the link") {
  auto a = make("rover");
  SendOptions lossy;
  lossy.reliable = false;
  lossy.to = std::vector<std::string>{"pilot"};
  a.conn->data.sendJson("telemetry", Json{{"volts", 11.7}}, lossy);
  auto sent = a.link->sentCopy();
  REQUIRE(sent.size() == 1);
  CHECK(sent[0].topic == "telemetry");
  CHECK(sent[0].text == R"({"volts":11.7})");
  CHECK_FALSE(sent[0].reliable);
  CHECK(sent[0].to == std::vector<std::string>{"pilot"});
}

TEST_CASE("DATA-2: dh.* reaches only its exact handler; * sees the rest") {
  auto a = make("rover");
  std::atomic<int> drive{0}, every{0}, hb{0};
  a.conn->data.on("drive", [&](const Message& m) {
    CHECK(m.json()["l"] == 1);
    ++drive;
  });
  Off off = a.conn->data.on("*", [&](const Message&) { ++every; });
  a.conn->data.on("dh.hb", [&](const Message&) { ++hb; });
  a.core->receive(msg("drive", R"({"l":1})"));
  a.core->receive(msg("dh.hb", R"({"hb":1})"));
  a.core->receive(msg("other", "x"));
  CHECK(waitFor([&] { return drive == 1 && hb == 1 && every == 2; }));
  off();
  off();  // twice is fine
  a.core->receive(msg("other", "x"));
  std::this_thread::sleep_for(20ms);
  CHECK(every == 2);
}

TEST_CASE("Message::json throws invalid_request for text that isn't JSON") {
  CHECK(codeOf([] { msg("t", "{nope").json(); }) == "invalid_request");
}

// -------------------------------------------------------------------- RPC

TEST_CASE("RPC-1/2: calls both ways, with codes passed through") {
  auto a = make("pilot");
  auto b = make("rover");
  wire(a, b);
  b.conn->rpc.handle("battery", [](const Json& payload, const RpcContext& ctx) {
    return Json{{"volts", 11.7}, {"asked", payload.value("n", 0)}, {"by", ctx.from}};
  });
  b.conn->rpc.handle("busy", [](const Json&, const RpcContext&) -> Json { throw Error("busy", "Calibrating."); });
  b.conn->rpc.handle("crash", [](const Json&, const RpcContext&) -> Json { throw std::runtime_error("boom"); });
  b.conn->rpc.handle("bad", [](const Json&, const RpcContext&) -> Json { return std::string("\xff\xfe"); });

  auto answer = a.conn->rpc.call("rover", "battery", Json{{"n", 3}}).get();
  CHECK(answer["volts"] == 11.7);
  CHECK(answer["asked"] == 3);
  CHECK(answer["by"] == "pilot");

  auto codeOfCall = [&](const std::string& method) {
    try {
      a.conn->rpc.call("rover", method).get();
    } catch (const Error& e) {
      return std::make_pair(e.code(), std::string(e.what()));
    }
    return std::make_pair(std::string(), std::string());
  };
  CHECK(codeOfCall("busy") == std::make_pair(std::string("busy"), std::string("Calibrating.")));
  CHECK(codeOfCall("crash").first == "rpc_error");
  CHECK(codeOfCall("crash").second == "boom");
  CHECK(codeOfCall("nope").first == "rpc_unknown_method");
  CHECK(codeOfCall("bad").first == "rpc_error");  // a result that can't be encoded

  // The request went to the callee only, reliably, on dh.rpc.
  auto first = a.link->sentCopy().front();
  CHECK(first.topic == "dh.rpc");
  CHECK(first.reliable);
  CHECK(first.to == std::vector<std::string>{"rover"});
  auto env = Json::parse(first.text);
  CHECK(env["rpc"] == 1);
  CHECK(env["kind"] == "req");
  CHECK(env["from"] == "pilot");
  CHECK(env["method"] == "battery");
}

TEST_CASE("RPC-2: a call times out with rpc_timeout") {
  auto a = make("pilot");
  auto b = make("rover");
  wire(a, b);
  a.link->drop = true;
  auto started = std::chrono::steady_clock::now();
  CHECK(codeOf([&] { a.conn->rpc.call("rover", "battery", nullptr, 50).get(); }) == "rpc_timeout");
  CHECK(std::chrono::steady_clock::now() - started >= 45ms);
}

TEST_CASE("RPC-3: only the callee's answer resolves a call") {
  auto a = make("pilot");
  auto b = make("rover");
  wire(a, b);
  b.conn->rpc.handle("battery", [](const Json&, const RpcContext&) { return Json(1); });
  b.link->spoofFrom = "someone-else";
  CHECK(codeOf([&] { a.conn->rpc.call("rover", "battery", nullptr, 100).get(); }) == "rpc_timeout");
}

TEST_CASE("RPC-4: calls refuse while the room is paused and fail when the connection ends") {
  auto a = make("pilot");
  auto b = make("rover");
  wire(a, b);
  a.core->setPaused(Held);
  CHECK(codeOf([&] { a.conn->rpc.call("rover", "battery").get(); }) == "room_paused");
  a.core->setPaused(std::nullopt);

  a.link->drop = true;
  auto pending = a.conn->rpc.call("rover", "battery");
  a.core->end("network");
  CHECK(codeOf([&] { pending.get(); }) == "not_connected");
}

TEST_CASE("RPC-2: an answer that's too large says so") {
  auto a = make("pilot");
  auto b = make("rover");
  wire(a, b);
  b.conn->rpc.handle("log", [](const Json&, const RpcContext&) { return Json(std::string(16 * 1024, 'x')); });
  CHECK(codeOf([&] { a.conn->rpc.call("rover", "log").get(); }) == "payload_too_large");
}

TEST_CASE("a handler can wait on a call of its own") {
  auto a = make("pilot");
  auto b = make("rover");
  wire(a, b);
  a.conn->rpc.handle("ack", [](const Json& p, const RpcContext&) { return p; });
  b.conn->rpc.handle("relay", [&](const Json&, const RpcContext& ctx) {
    return b.conn->rpc.call(ctx.from, "ack", Json{{"seq", 7}}, 2000).get();
  });
  auto answer = a.conn->rpc.call("rover", "relay", nullptr, 3000).get();
  CHECK(answer["seq"] == 7);
}

TEST_CASE("a handler that throws doesn't stop the event thread") {
  auto a = make("rover");
  std::atomic<int> after{0};
  a.conn->data.on("t", [](const Message&) { throw std::runtime_error("app bug"); });
  a.conn->data.on("u", [&](const Message&) { ++after; });
  a.core->receive(msg("t", "x"));
  a.core->receive(msg("u", "x"));
  CHECK(waitFor([&] { return after == 1; }));
}

// --------------------------------------------------------------- failsafe

namespace {
struct Watch {
  std::mutex mu;
  std::vector<std::string> log;
  void add(std::string s) {
    std::lock_guard<std::mutex> lock(mu);
    log.push_back(std::move(s));
  }
  std::vector<std::string> get() {
    std::lock_guard<std::mutex> lock(mu);
    return log;
  }
  size_t size() { return get().size(); }
};
void listen(Failsafe& f, Watch& w) {
  f.onStop([&w](FailsafeReason r) { w.add(std::string("stop ") + toString(r)); });
  f.onResume([&w] { w.add("resume"); });
}
}  // namespace

TEST_CASE("FS-3: idle, active on input, stopped after silence, active again on input") {
  // Declared before the connection: its failsafes stop (and call back) when it ends.
  Watch w;
  auto a = make("rover");
  FailsafeOptions options;
  options.topics = std::vector<std::string>{"drive"};
  options.timeoutMs = 60;
  auto f = a.conn->failsafe(options);
  listen(f, w);
  CHECK((f.state() == FailsafeState::Idle));
  std::this_thread::sleep_for(100ms);  // silence before any input doesn't stop it
  CHECK(w.size() == 0);
  a.core->receive(msg("telemetry", "x"));  // not a watched topic
  a.core->receive(msg("dh.hb", "x"));      // FS-2: never input
  std::this_thread::sleep_for(20ms);
  CHECK((f.state() == FailsafeState::Idle));
  a.core->receive(msg("drive", "x"));
  CHECK(waitFor([&] { return f.state() == FailsafeState::Active; }));
  CHECK(waitFor([&] { return w.get() == std::vector<std::string>{"stop timeout"}; }));
  CHECK((f.reason() == FailsafeReason::Timeout));
  a.core->receive(msg("drive", "x"));
  CHECK(waitFor([&] { return w.size() == 2; }));
  CHECK(w.get()[1] == "resume");
}

TEST_CASE("FS-3: the sender leaving stops it") {
  // Declared before the connection: its failsafes stop (and call back) when it ends.
  Watch w;
  auto a = make("rover");
  FailsafeOptions options;
  options.timeoutMs = 0;  // no timer
  auto f = a.conn->failsafe(options);
  listen(f, w);
  a.core->receive(msg("drive", "x", "pilot"));
  CHECK(waitFor([&] { return f.active(); }));
  a.core->participantLeft(Participant{"someone-else", {}, {}, {}});
  std::this_thread::sleep_for(30ms);
  CHECK(f.active());
  a.core->participantLeft(Participant{"pilot", {}, {}, {}});
  CHECK(waitFor([&] { return w.get() == std::vector<std::string>{"stop sender_left"}; }));
}

TEST_CASE("FS-4/5: the pause and the link stop it; only input brings it back") {
  // Declared before the connection: its failsafes stop (and call back) when it ends.
  Watch w;
  auto a = make("rover");
  auto f = a.conn->failsafe();
  listen(f, w);
  a.core->receive(msg("drive", "x"));
  CHECK(waitFor([&] { return f.active(); }));
  a.core->setPaused(Held);
  CHECK(waitFor([&] { return w.size() == 1; }));
  CHECK(w.get()[0] == "stop paused");
  a.core->receive(msg("drive", "x"));  // ignored while paused
  a.core->setPaused(std::nullopt);     // resuming the room doesn't resume it
  std::this_thread::sleep_for(30ms);
  CHECK((f.state() == FailsafeState::Stopped));
  a.core->receive(msg("drive", "x"));
  CHECK(waitFor([&] { return w.size() == 2; }));
  a.core->linkState(detail::Half::Data, ConnectionState::Reconnecting);
  CHECK(waitFor([&] { return w.size() == 3; }));
  CHECK(w.get()[2] == "stop reconnecting");
  a.core->linkState(detail::Half::Data, ConnectionState::Connected);  // coming back doesn't resume
  std::this_thread::sleep_for(30ms);
  CHECK((f.state() == FailsafeState::Stopped));
  a.core->end("network");
  std::this_thread::sleep_for(30ms);
  CHECK(w.size() == 3);  // already stopped: one stop per stop
}

TEST_CASE("FS-2: input that arrived while paused stays ignored after the room resumes") {
  auto a = make("rover");
  auto f = a.conn->failsafe();
  a.core->receive(msg("drive", "x"));
  CHECK(waitFor([&] { return f.active(); }));
  a.core->setPaused(Held);
  CHECK(waitFor([&] { return f.state() == FailsafeState::Stopped; }));
  // Hold the event thread so the message and the resume queue up behind it, in that order.
  std::promise<void> release;
  auto held = release.get_future().share();
  a.core->events().post([held] { held.wait(); });
  a.core->receive(msg("drive", "x"));  // arrives while paused
  a.core->setPaused(std::nullopt);     // the resume comes in after it
  release.set_value();
  std::this_thread::sleep_for(50ms);
  CHECK((f.state() == FailsafeState::Stopped));
  CHECK((f.reason() == FailsafeReason::Paused));
}

TEST_CASE("FS-4: made in a paused room, it announces its stop once") {
  // Declared before the connection: its failsafes stop (and call back) when it ends.
  Watch w;
  auto a = make("rover", {"data.publish"}, Held);
  auto f = a.conn->failsafe();
  listen(f, w);
  CHECK((f.state() == FailsafeState::Stopped));
  CHECK(waitFor([&] { return w.size() == 1; }));
  std::this_thread::sleep_for(20ms);
  CHECK(w.get() == std::vector<std::string>{"stop paused"});
}

TEST_CASE("FS-1: a negative timeout is refused; * means every topic") {
  auto a = make("rover");
  FailsafeOptions bad;
  bad.timeoutMs = -1;
  CHECK(codeOf([&] { a.conn->failsafe(bad); }) == "invalid_request");
  FailsafeOptions every;
  every.topics = std::vector<std::string>{"*"};
  auto f = a.conn->failsafe(every);
  a.core->receive(msg("anything", "x"));
  CHECK(waitFor([&] { return f.active(); }));
}

// ------------------------------------------------- review regressions

TEST_CASE("a throwing app handler doesn't keep the failsafe from the pause or the end") {
  // Declared before the connection: its failsafes stop (and call back) when it ends.
  Watch w;
  auto a = make("rover");
  a.conn->onPaused([](const std::optional<PauseState>&) { throw std::runtime_error("app bug"); });
  a.conn->onDisconnected([](const std::string&) { throw std::runtime_error("app bug"); });
  auto f = a.conn->failsafe();
  listen(f, w);
  a.core->receive(msg("drive", "x"));
  CHECK(waitFor([&] { return f.active(); }));
  a.core->setPaused(Held);
  CHECK(waitFor([&] { return w.size() == 1; }));
  CHECK(w.get()[0] == "stop paused");
}

TEST_CASE("dropping the failsafe handle doesn't turn it off") {
  // Declared before the connection: its failsafes stop (and call back) when it ends.
  std::atomic<int> stops{0};
  auto a = make("rover");
  a.conn->failsafe().onStop([&](FailsafeReason) { ++stops; });  // handle dropped at once
  a.core->receive(msg("drive", "x"));
  std::this_thread::sleep_for(20ms);
  a.core->setPaused(Held);
  CHECK(waitFor([&] { return stops == 1; }));
}

TEST_CASE("DATA-4: an RPC request from a server goes unanswered") {
  auto a = make("rover");
  std::atomic<int> called{0};
  a.conn->rpc.handle("battery", [&](const Json&, const RpcContext&) {
    ++called;
    return Json(1);
  });
  // Claims to be from "admin", but the relay says nobody in the room sent it.
  a.core->receive(msg("dh.rpc", R"({"rpc":1,"kind":"req","id":"x1","method":"battery","from":"admin"})", std::nullopt));
  std::this_thread::sleep_for(50ms);
  CHECK(called == 0);
  CHECK(a.link->sentCopy().empty());
}

TEST_CASE("RPC envelopes with the wrong types are errors, not crashes") {
  auto a = make("pilot");
  auto b = make("rover");
  wire(a, b);
  a.core->receive(msg("dh.rpc", R"({"rpc":"1","kind":"req","id":"x","method":"m"})", "rover"));  // ignored
  b.link->drop = true;  // answer by hand below
  auto pending = a.conn->rpc.call("rover", "battery", nullptr, 2000);
  auto sent = a.link->sentCopy();
  REQUIRE(sent.size() == 1);
  auto id = Json::parse(sent[0].text)["id"].get<std::string>();
  a.core->receive(msg("dh.rpc", R"({"rpc":1,"kind":"res","id":")" + id + R"(","ok":1,"payload":2})", "rover"));
  CHECK(codeOf([&] { pending.get(); }) == "rpc_error");
}

TEST_CASE("a connection destroyed inside its own handler doesn't crash") {
  auto side = make("rover");
  std::weak_ptr<detail::Core> core = side.core;
  side.core.reset();  // only the connection owns its core now
  std::unique_ptr<Connection> conn = std::move(side.conn);
  std::atomic<bool> done{false};
  conn->data.on("bye", [&](const Message&) {
    conn.reset();  // the core and its event thread go away under this handler
    done = true;
  });
  if (auto c = core.lock()) c->receive(msg("bye", "x"));
  CHECK(waitFor([&] { return done.load(); }));
  CHECK(waitFor([&] { return core.expired(); }));
}

// ------------------------------------------------------------------ link

TEST_CASE("LINK-1: disconnect() ends it for good with reason client") {
  auto a = make("rover");
  std::string reason;
  std::atomic<int> count{0};
  std::mutex mu;
  a.conn->onDisconnected([&](const std::string& r) {
    std::lock_guard<std::mutex> lock(mu);
    reason = r;
    ++count;
  });
  a.conn->disconnect();
  a.conn->disconnect();
  CHECK(a.link->closed);
  CHECK(a.media->disconnected);
  CHECK(waitFor([&] { return count == 1; }));
  CHECK(reason == "client");
  a.core->linkState(detail::Half::Data, ConnectionState::Connected);  // nothing comes back from disconnected
  CHECK((a.conn->state() == ConnectionState::Disconnected));
}

TEST_CASE("LINK-1: the connection is up while both halves are, and over when either ends") {
  auto a = make("rover");
  std::mutex mu;
  std::vector<std::string> seen;
  auto note = [&](std::string what) {
    std::lock_guard<std::mutex> lock(mu);
    seen.push_back(std::move(what));
  };
  a.conn->onReconnecting([&] { note("reconnecting"); });
  a.conn->onReconnected([&] { note("reconnected"); });
  a.conn->onDisconnected([&](const std::string& reason) { note(reason); });
  a.core->linkState(detail::Half::Media, ConnectionState::Reconnecting);
  CHECK((a.conn->state() == ConnectionState::Reconnecting));
  CHECK(codeOf([&] { a.conn->data.send("drive", "x"); }) == "");  // the data link is fine
  a.core->linkState(detail::Half::Data, ConnectionState::Reconnecting);
  a.core->linkState(detail::Half::Media, ConnectionState::Connected);
  CHECK((a.conn->state() == ConnectionState::Reconnecting));
  a.core->linkState(detail::Half::Data, ConnectionState::Connected);
  CHECK((a.conn->state() == ConnectionState::Connected));
  a.core->end("removed");  // as either half reports it
  a.core->end("network");
  CHECK(waitFor([&] { return a.link->closed && a.media->disconnected; }));  // the other half is let go
  std::lock_guard<std::mutex> lock(mu);
  CHECK(seen == std::vector<std::string>{"reconnecting", "reconnected", "removed"});
}

TEST_CASE("FS-4: disconnect() stops the failsafe before the connection has finished leaving") {
  std::atomic<int> stops{0};
  std::atomic<bool> stoppedInTime{false};
  auto robot = make("robot");
  FailsafeOptions noTimer;
  noTimer.timeoutMs = 0;
  auto failsafe = robot.conn->failsafe(noTimer);
  failsafe.onStop([&](FailsafeReason r) {
    if (r == FailsafeReason::Disconnected) ++stops;
  });
  robot.core->receive(msg("drive", "x"));
  REQUIRE(waitFor([&] { return failsafe.active(); }));
  // Leaving can take seconds when the network is slow about it.
  robot.link->onLeave = [&] { stoppedInTime = waitFor([&] { return stops == 1; }, 500ms); };
  robot.conn->disconnect();
  CHECK(stoppedInTime);
  CHECK(robot.media->disconnected);
  CHECK(waitFor([&] { return stops == 1; }));
}

TEST_CASE("destroying a connection runs its last events first") {
  std::atomic<int> count{0};
  {
    auto a = make("rover");
    a.conn->onDisconnected([&](const std::string&) { ++count; });
  }
  CHECK(count == 1);
}

// ------------------------------------------------------------------ media

TEST_CASE("video plans follow the room, scaled by the options") {
  Json room = {{"resolution", "720p"}, {"width", 1280},          {"height", 720},    {"framerate", 30},
               {"maxBitrateKbps", 2000}, {"codec", "auto"}, {"simulcast", true}, {"priority", "balanced"}};
  auto plan = detail::videoPlan(room, {});
  CHECK(plan.width == 1280);
  CHECK(plan.maxBitrateKbps == 2000);
  CHECK_FALSE(plan.codec);  // auto
  CHECK(plan.simulcast == true);

  VideoOptions bigger;
  bigger.resolution = "1080p";
  plan = detail::videoPlan(room, bigger);
  CHECK(plan.width == 1920);
  CHECK(plan.maxBitrateKbps == 3529);  // 2000 * 3000 / 1700, rounded

  VideoOptions faster;
  faster.framerate = 60;
  CHECK(detail::videoPlan(nullptr, faster).maxBitrateKbps == 2550);  // auto 720p at 60 fps

  VideoOptions own;
  own.maxBitrateKbps = 900;
  own.codec = "h264";
  plan = detail::videoPlan(room, own);
  CHECK(plan.maxBitrateKbps == 900);
  CHECK(plan.codec == "h264");

  CHECK_FALSE(detail::videoPlan(nullptr, {}).maxBitrateKbps);
  VideoOptions bad;
  bad.codec = "mpeg2";
  CHECK(codeOf([&] { detail::videoPlan(room, bad); }) == "invalid_request");
  bad = {};
  bad.framerate = 0;
  CHECK(codeOf([&] { detail::videoPlan(room, bad); }) == "invalid_request");
}

TEST_CASE("audio plans") {
  Json room = {{"quality", "speech"}, {"maxBitrateKbps", 24}, {"dtx", true}};
  auto plan = detail::audioPlan(room, {});
  CHECK(plan.maxBitrateKbps == 24);
  CHECK(plan.stereo == false);
  CHECK(plan.dtx == true);
  AudioOptions music;
  music.quality = "music_stereo";
  plan = detail::audioPlan(room, music);
  CHECK(plan.maxBitrateKbps == 64);
  CHECK(plan.stereo == true);
  AudioOptions bad;
  bad.quality = "loud";
  CHECK(codeOf([&] { detail::audioPlan(room, bad); }) == "invalid_request");
}

TEST_CASE("publishing works with a server that doesn't send media settings") {
  // The fake refuses to publish with "unsupported": getting that far means the plan was made.
  auto camera = make("camera", {"video.publish", "audio.publish"});
  REQUIRE(camera.conn->media().is_null());
  CHECK(codeOf([&] { camera.conn->video.publish({640, 360}); }) == "unsupported");
  CHECK(codeOf([&] { camera.conn->video.publishEncoded({Codec::H264, 640, 360}); }) == "unsupported");
  CHECK(codeOf([&] { camera.conn->audio.publish({48000, 1}); }) == "unsupported");
}

TEST_CASE("CAP-3: publishing without the capability fails locally") {
  auto a = make("rover", {"data.publish"});
  CHECK(codeOf([&] { a.conn->video.publish({640, 480}); }) == "insufficient_capability");
  CHECK(codeOf([&] { a.conn->video.publishEncoded({Codec::H264, 640, 480}); }) == "insufficient_capability");
  CHECK(codeOf([&] { a.conn->audio.publish({48000, 1}); }) == "insufficient_capability");
}
