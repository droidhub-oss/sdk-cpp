// Unit tests: everything but the LiveKit transport, which a fake replaces.
// Two fake connections can be wired together so data and RPC go both ways.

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

#include "core.h"
#include "droidhub/droidhub.h"
#include "http.h"
#include "media_plan.h"
#include "transport.h"

using namespace droidhub;
using namespace std::chrono_literals;

namespace droidhub::detail {
std::unique_ptr<Connection> connectLiveKit(const Grant&) { throw Error("unsupported", "No LiveKit in the unit tests."); }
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

class FakeTransport : public detail::Transport {
 public:
  explicit FakeTransport(std::string identity) : identity_(std::move(identity)) {}

  void sendData(const std::string& topic, const std::vector<std::uint8_t>& data, const std::vector<std::string>& to,
                bool reliable) override {
    {
      std::lock_guard<std::mutex> lock(mu);
      sent.push_back({topic, std::string(data.begin(), data.end()), to, reliable});
    }
    if (drop) return;
    if (auto peer = peerCore.lock()) {
      if (!to.empty() && std::find(to.begin(), to.end(), peer->identity()) == to.end()) return;
      Message m;
      m.topic = topic;
      m.from = spoofFrom ? *spoofFrom : identity_;
      m.bytes = data;
      peer->receive(m);
    }
  }
  std::vector<Participant> participants() const override { return {}; }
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
  void disconnect() override {
    if (onLeave) onLeave();
    disconnected = true;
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
  std::atomic<bool> disconnected{false};
  std::mutex mu;
  std::vector<Sent> sent;
};

Grant grantFor(const std::string& identity, std::vector<std::string> can = {"data.publish"}) {
  Grant g;
  g.transportKind = "livekit";
  g.roomId = "room_1";
  g.identity = identity;
  g.can = std::move(can);
  return g;
}

struct Side {
  std::shared_ptr<detail::Core> core;
  FakeTransport* transport;
  std::unique_ptr<Connection> conn;
};

Side make(const std::string& identity, std::vector<std::string> can = {"data.publish"}) {
  auto core = std::make_shared<detail::Core>(grantFor(identity, std::move(can)));
  auto transport = std::make_unique<FakeTransport>(identity);
  FakeTransport* raw = transport.get();
  auto conn = std::make_unique<Connection>(core, std::move(transport));
  return {core, raw, std::move(conn)};
}

void wire(Side& a, Side& b) {
  a.transport->peerCore = b.core;
  b.transport->peerCore = a.core;
}

Message msg(const std::string& topic, const std::string& text, std::optional<std::string> from = "pilot") {
  Message m;
  m.topic = topic;
  m.from = std::move(from);
  m.bytes.assign(text.begin(), text.end());
  return m;
}

const char* EstopMeta = R"({"droidhub":{"v":1,"controller":null,"estop":{"at":"2026-12-29T10:00:00Z","reason":"test"}}})";
const char* ClearMeta = R"({"droidhub":{"v":1,"controller":null,"estop":null}})";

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

TEST_CASE("ESTOP-1/4: the e-stop comes from the room's metadata, and an unknown version fails safe") {
  CHECK_FALSE(detail::estopFrom(""));
  CHECK_FALSE(detail::estopFrom("not json"));
  CHECK_FALSE(detail::estopFrom(ClearMeta));
  CHECK_FALSE(detail::estopFrom(R"({"other":1})"));
  auto e = detail::estopFrom(EstopMeta);
  REQUIRE(e);
  CHECK(e->at == "2026-12-29T10:00:00Z");
  CHECK(e->reason == "test");
  // No v at all (an older server): read as usual.
  CHECK(detail::estopFrom(R"({"droidhub":{"estop":{"at":"t","reason":null}}})")->reason == std::nullopt);
  // A version this SDK can't read: treated as e-stopped.
  CHECK(detail::estopFrom(R"({"droidhub":{"v":2,"estop":null}})"));
  CHECK(detail::estopFrom(R"({"droidhub":{"v":"1","estop":null}})"));
  CHECK(detail::estopFrom(R"({"droidhub":{"v":null,"estop":null}})"));
  CHECK(detail::estopFrom(R"({"droidhub":{"v":true,"estop":null}})"));
  CHECK(detail::estopFrom(R"({"droidhub":{"v":2,"estop":null}})")->reason->find("update") != std::string::npos);
}

TEST_CASE("participants and capabilities come from metadata") {
  CHECK_FALSE(detail::grantedCan(""));
  CHECK_FALSE(detail::grantedCan(R"({"camera":"front"})"));
  CHECK(*detail::grantedCan(R"({"can":["data.publish",3,"video.publish"]})") ==
        std::vector<std::string>{"data.publish", "video.publish"});
  auto p = detail::participantFrom("pilot", "", R"({"can":["data.publish"],"camera":"front"})");
  CHECK(p.identity == "pilot");
  CHECK_FALSE(p.name);
  CHECK(p.video == "front");
  CHECK(p.can.size() == 1);
}

TEST_CASE("CAP-1: capabilities follow the connection's own metadata, announced once per change") {
  auto a = make("rover");
  std::atomic<int> events{0};
  std::vector<std::string> last;
  std::mutex mu;
  a.conn->onCapabilities([&](const std::vector<std::string>& can) {
    std::lock_guard<std::mutex> lock(mu);
    last = can;
    ++events;
  });
  a.core->ownGrant(R"({"can":["data.publish"]})");  // same: nothing
  a.core->ownGrant(R"({"can":["data.publish","video.publish"]})");
  a.core->ownGrant(R"({"can":["video.publish","data.publish"]})");  // same set: nothing
  CHECK(waitFor([&] { return events == 1; }));
  std::this_thread::sleep_for(20ms);
  CHECK(events == 1);
  CHECK(a.conn->can().size() == 2);
  a.core->ownGrant(R"({"camera":"x"})");  // doesn't say: nothing
  std::this_thread::sleep_for(20ms);
  CHECK(events == 1);
}

TEST_CASE("ESTOP-3: a change emits an event; the state at join is quiet") {
  auto a = make("rover");
  std::atomic<int> latched{0}, cleared{0};
  a.conn->onEstop([&](const std::optional<Estop>& e) { e ? ++latched : ++cleared; });
  a.core->roomMetadata(EstopMeta, true);
  std::this_thread::sleep_for(20ms);
  CHECK(latched == 0);
  CHECK(a.conn->estop());
  a.core->roomMetadata(ClearMeta);
  a.core->roomMetadata(ClearMeta);  // no change
  a.core->roomMetadata(EstopMeta);
  CHECK(waitFor([&] { return cleared == 1 && latched == 1; }));
}

// ------------------------------------------------------------------- data

TEST_CASE("DATA-5: sending refuses in order: ended, capability, e-stop, then topic and size") {
  SUBCASE("capability") {
    auto a = make("viewer", {"video.receive"});
    auto err = codeOf([&] { a.conn->data.send("drive", "x"); });
    CHECK(err == "insufficient_capability");
    try {
      a.conn->data.send("drive", "x");
    } catch (const Error& e) {
      CHECK(e.status() == 403);
    }
    CHECK(a.transport->sentCopy().empty());
  }
  SUBCASE("e-stop before topic checks") {
    auto a = make("rover");
    a.core->roomMetadata(EstopMeta, true);
    CHECK(codeOf([&] { a.conn->data.send("dh.x", "x"); }) == "estopped");
    CHECK(codeOf([&] { a.conn->data.send("drive", "x"); }) == "estopped");
  }
  SUBCASE("topics and sizes") {
    auto a = make("rover");
    CHECK(codeOf([&] { a.conn->data.send("dh.hb", "x"); }) == "invalid_request");
    CHECK(codeOf([&] { a.conn->data.send("", "x"); }) == "invalid_request");
    CHECK(codeOf([&] { a.conn->data.send(std::string(129, 't'), "x"); }) == "invalid_request");
    CHECK(codeOf([&] { a.conn->data.send(std::string(128, 't'), "x"); }) == "");
    CHECK(codeOf([&] { a.conn->data.send("big", std::string(15 * 1024 + 1, 'x')); }) == "payload_too_large");
    CHECK(codeOf([&] { a.conn->data.send("big", std::string(15 * 1024, 'x')); }) == "");
    CHECK(a.transport->sentCopy().size() == 2);
  }
  SUBCASE("ended") {
    auto a = make("rover");
    a.conn->disconnect();
    CHECK(codeOf([&] { a.conn->data.send("drive", "x"); }) == "not_connected");
  }
}

TEST_CASE("DATA-1: options reach the transport") {
  auto a = make("rover");
  SendOptions lossy;
  lossy.reliable = false;
  lossy.to = std::vector<std::string>{"pilot"};
  a.conn->data.sendJson("telemetry", Json{{"volts", 11.7}}, lossy);
  auto sent = a.transport->sentCopy();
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
  auto first = a.transport->sentCopy().front();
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
  a.transport->drop = true;
  auto started = std::chrono::steady_clock::now();
  CHECK(codeOf([&] { a.conn->rpc.call("rover", "battery", nullptr, 50).get(); }) == "rpc_timeout");
  CHECK(std::chrono::steady_clock::now() - started >= 45ms);
}

TEST_CASE("RPC-3: only the callee's answer resolves a call") {
  auto a = make("pilot");
  auto b = make("rover");
  wire(a, b);
  b.conn->rpc.handle("battery", [](const Json&, const RpcContext&) { return Json(1); });
  b.transport->spoofFrom = "someone-else";
  CHECK(codeOf([&] { a.conn->rpc.call("rover", "battery", nullptr, 100).get(); }) == "rpc_timeout");
}

TEST_CASE("RPC-4: calls refuse while e-stopped and fail when the link ends") {
  auto a = make("pilot");
  auto b = make("rover");
  wire(a, b);
  a.core->roomMetadata(EstopMeta, true);
  CHECK(codeOf([&] { a.conn->rpc.call("rover", "battery").get(); }) == "estopped");
  a.core->roomMetadata(ClearMeta, true);

  a.transport->drop = true;
  auto pending = a.conn->rpc.call("rover", "battery");
  a.core->link(ConnectionState::Disconnected, "network");
  CHECK(codeOf([&] { pending.get(); }) == "not_connected");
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

TEST_CASE("FS-4/5: e-stop and link stop it; only input brings it back") {
  // Declared before the connection: its failsafes stop (and call back) when it ends.
  Watch w;
  auto a = make("rover");
  auto f = a.conn->failsafe();
  listen(f, w);
  a.core->receive(msg("drive", "x"));
  CHECK(waitFor([&] { return f.active(); }));
  a.core->roomMetadata(EstopMeta);
  CHECK(waitFor([&] { return w.size() == 1; }));
  CHECK(w.get()[0] == "stop estop");
  a.core->receive(msg("drive", "x"));  // ignored while e-stopped
  a.core->roomMetadata(ClearMeta);     // clearing doesn't resume
  std::this_thread::sleep_for(30ms);
  CHECK((f.state() == FailsafeState::Stopped));
  a.core->receive(msg("drive", "x"));
  CHECK(waitFor([&] { return w.size() == 2; }));
  a.core->link(ConnectionState::Reconnecting);
  CHECK(waitFor([&] { return w.size() == 3; }));
  CHECK(w.get()[2] == "stop reconnecting");
  a.core->link(ConnectionState::Connected);  // coming back doesn't resume
  std::this_thread::sleep_for(30ms);
  CHECK((f.state() == FailsafeState::Stopped));
  a.core->link(ConnectionState::Disconnected, "network");
  std::this_thread::sleep_for(30ms);
  CHECK(w.size() == 3);  // already stopped: one stop per stop
}

TEST_CASE("FS-2: input that arrived while e-stopped stays ignored after the clear") {
  auto a = make("rover");
  auto f = a.conn->failsafe();
  a.core->receive(msg("drive", "x"));
  CHECK(waitFor([&] { return f.active(); }));
  a.core->roomMetadata(EstopMeta);
  CHECK(waitFor([&] { return f.state() == FailsafeState::Stopped; }));
  // Hold the event thread so the message and the clear queue up behind it, in that order.
  std::promise<void> release;
  auto held = release.get_future().share();
  a.core->events().post([held] { held.wait(); });
  a.core->receive(msg("drive", "x"));  // arrives while e-stopped
  a.core->roomMetadata(ClearMeta);     // the clear comes in after it
  release.set_value();
  std::this_thread::sleep_for(50ms);
  CHECK((f.state() == FailsafeState::Stopped));
  CHECK((f.reason() == FailsafeReason::Estop));
}

TEST_CASE("FS-4: made in an e-stopped room, it announces its stop once") {
  // Declared before the connection: its failsafes stop (and call back) when it ends.
  Watch w;
  auto a = make("rover");
  a.core->roomMetadata(EstopMeta, true);
  auto f = a.conn->failsafe();
  listen(f, w);
  CHECK((f.state() == FailsafeState::Stopped));
  CHECK(waitFor([&] { return w.size() == 1; }));
  std::this_thread::sleep_for(20ms);
  CHECK(w.get() == std::vector<std::string>{"stop estop"});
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

TEST_CASE("a throwing app handler doesn't keep the failsafe from the e-stop or the end") {
  // Declared before the connection: its failsafes stop (and call back) when it ends.
  Watch w;
  auto a = make("rover");
  a.conn->onEstop([](const std::optional<Estop>&) { throw std::runtime_error("app bug"); });
  a.conn->onDisconnected([](const std::string&) { throw std::runtime_error("app bug"); });
  auto f = a.conn->failsafe();
  listen(f, w);
  a.core->receive(msg("drive", "x"));
  CHECK(waitFor([&] { return f.active(); }));
  a.core->roomMetadata(EstopMeta);
  CHECK(waitFor([&] { return w.size() == 1; }));
  CHECK(w.get()[0] == "stop estop");
}

TEST_CASE("dropping the failsafe handle doesn't turn it off") {
  // Declared before the connection: its failsafes stop (and call back) when it ends.
  std::atomic<int> stops{0};
  auto a = make("rover");
  a.conn->failsafe().onStop([&](FailsafeReason) { ++stops; });  // handle dropped at once
  a.core->receive(msg("drive", "x"));
  std::this_thread::sleep_for(20ms);
  a.core->roomMetadata(EstopMeta);
  CHECK(waitFor([&] { return stops == 1; }));
}

TEST_CASE("DATA-4: an RPC request whose sender isn't known goes unanswered") {
  auto a = make("rover");
  std::atomic<int> called{0};
  a.conn->rpc.handle("battery", [&](const Json&, const RpcContext&) {
    ++called;
    return Json(1);
  });
  // Claims to be from "admin", but the media server doesn't say who sent it.
  a.core->receive(msg("dh.rpc", R"({"rpc":1,"kind":"req","id":"x1","method":"battery","from":"admin"})", std::nullopt));
  std::this_thread::sleep_for(50ms);
  CHECK(called == 0);
  CHECK(a.transport->sentCopy().empty());
}

TEST_CASE("RPC envelopes with the wrong types are errors, not crashes") {
  auto a = make("pilot");
  auto b = make("rover");
  wire(a, b);
  a.core->receive(msg("dh.rpc", R"({"rpc":"1","kind":"req","id":"x","method":"m"})", "rover"));  // ignored
  b.transport->drop = true;  // answer by hand below
  auto pending = a.conn->rpc.call("rover", "battery", nullptr, 2000);
  auto sent = a.transport->sentCopy();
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
  CHECK(a.transport->disconnected);
  CHECK(waitFor([&] { return count == 1; }));
  CHECK(reason == "client");
  a.core->link(ConnectionState::Connected);  // nothing comes back from disconnected
  CHECK((a.conn->state() == ConnectionState::Disconnected));
}

TEST_CASE("FS-4: disconnect() stops the failsafe before the transport has finished leaving") {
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
  robot.transport->onLeave = [&] { stoppedInTime = waitFor([&] { return stops == 1; }, 500ms); };
  robot.conn->disconnect();
  CHECK(stoppedInTime);
  CHECK(robot.transport->disconnected);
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
