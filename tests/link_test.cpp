// The data link against a stand-in for the relay (tests/relay.h): joining,
// coming back after a drop, what ends a connection, and data on a slow link.
// A port of sdk-js test/link.test.mjs.

#include <doctest/doctest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <thread>

#include "connect.h"
#include "droidhub/droidhub.h"
#include "encoding.h"
#include "link.h"
#include "relay.h"

using namespace droidhub;
using namespace std::chrono_literals;
using droidhub::testing::Client;
using droidhub::testing::FakeRelay;

namespace {

template <typename Pred>
bool until(Pred pred, std::chrono::milliseconds timeout = 4000ms) {
  const auto end = std::chrono::steady_clock::now() + timeout;
  while (!pred()) {
    if (std::chrono::steady_clock::now() > end) return false;
    std::this_thread::sleep_for(2ms);
  }
  return true;
}

Grant grantFor(const std::string& url) {
  Grant g;
  g.dataKind = "websocket";
  g.dataUrl = url;
  g.dataToken = "grant-token";
  g.roomId = "room_1";
  g.identity = "cam";
  g.can = {"data.publish"};
  return g;
}

std::optional<Error> errorOf(const std::function<void()>& fn) {
  try {
    fn();
  } catch (const Error& e) {
    return e;
  }
  return std::nullopt;
}
std::string codeOf(const std::function<void()>& fn) {
  auto e = errorOf(fn);
  return e ? e->code() : "";
}

/** What a connection says happened, in order. */
class Seen {
 public:
  void add(std::string what) {
    std::lock_guard<std::mutex> lock(mu_);
    all_.push_back(std::move(what));
  }
  std::vector<std::string> all() const {
    std::lock_guard<std::mutex> lock(mu_);
    return all_;
  }
  void watch(Connection& c) {
    c.onReconnecting([this] { add("reconnecting"); });
    c.onReconnected([this] { add("reconnected"); });
    c.onDisconnected([this](const std::string& reason) { add("disconnected:" + reason); });
    c.onPaused([this](const std::optional<PauseState>& p) { add(p ? "paused:" + p->reason.value_or("-") : "resumed"); });
    c.onParticipantJoined([this](const Participant& p) { add("joined:" + p.identity); });
    c.onParticipantLeft([this](const Participant& p) { add("left:" + p.identity); });
  }

 private:
  mutable std::mutex mu_;
  std::vector<std::string> all_;
};

using Strings = std::vector<std::string>;

detail::LinkTimes hurried() {
  detail::LinkTimes t;
  t.silence = 300ms;
  t.comeBack = 800ms;
  t.join = 400ms;
  t.retry = 50ms;
  return t;
}

}  // namespace

TEST_CASE("base64 and SHA-1") {
  CHECK(detail::base64("") == "");
  CHECK(detail::base64("f") == "Zg==");
  CHECK(detail::base64("fo") == "Zm8=");
  CHECK(detail::base64("foobar") == "Zm9vYmFy");
  std::string every;
  for (int i = 0; i < 256; ++i) every += static_cast<char>(i);
  for (std::size_t n = 0; n <= every.size(); ++n)
    CHECK(detail::fromBase64(detail::base64(every.substr(0, n))) == every.substr(0, n));
  CHECK_THROWS(detail::fromBase64("a"));
  CHECK_THROWS(detail::fromBase64("ab*="));
  CHECK_THROWS(detail::fromBase64("===="));
  // RFC 6455, 1.3, and FIPS 180's own examples (one, two blocks).
  CHECK(detail::webSocketAccept("dGhlIHNhbXBsZSBub25jZQ==") == "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=");
  auto hex = [](const std::string& s) {
    std::string out;
    for (auto b : detail::sha1(s)) {
      out += "0123456789abcdef"[b >> 4];
      out += "0123456789abcdef"[b & 15];
    }
    return out;
  };
  CHECK(hex("abc") == "a9993e364706816aba3e25717850c26c9cd0d89d");
  CHECK(hex("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq") == "84983e441c3bd26ebaae4aa1f95129e5e54670f1");
}

TEST_CASE("DATA-3: text travels as text, unless its escapes would make it longer than base64") {
  auto frame = [](const std::string& payload, bool text) {
    return Json::parse(detail::dataFrame("t", payload, text, std::nullopt, true));
  };
  CHECK(frame(R"({"a":1})", true)["text"] == R"({"a":1})");
  CHECK(frame("h\xc3\xa9", true)["text"] == "h\xc3\xa9");
  CHECK(frame(std::string(15360, '\x01'), true)["b64"].get<std::string>().size() == 20480);
  CHECK(frame(std::string(3, '\0'), false)["b64"] == "AAAA");
  CHECK(frame("\xff\xfe", true)["b64"] == "//4=");  // not UTF-8
  CHECK(frame("", true)["text"] == "");
  CHECK(detail::dataFrame("t", std::string(15360, '"'), true, std::nullopt, true).size() < 64 * 1024);
  CHECK(codeOf([] { detail::dataFrame("\xff", "x", true, std::nullopt, true); }) == "invalid_request");
}

// ---------------------------------------------------------------- joining

TEST_CASE("joining, and data both ways") {
  FakeRelay relay;
  relay.answer([](Client& c) {
    return std::vector<Json>{
        FakeRelay::ready(c, {{"participants", Json::array({FakeRelay::participant("pilot", "Pilot")})}}),
        {{"t", "data"}, {"topic", "hi"}, {"from", "pilot"}, {"text", "early"}},
        {{"t", "data"}, {"topic", "bin"}, {"from", nullptr}, {"b64", "AAEC"}},
        {{"t", "left"}, {"participant", FakeRelay::participant("pilot", "Pilot")}}};
  });
  Seen seen;
  std::vector<Refusal> refusals;
  std::mutex mu;
  auto conn = detail::joinRoom(grantFor(relay.url));
  FailsafeOptions onHi;
  onHi.topics = Strings{"hi"};
  onHi.timeoutMs = 0;
  auto failsafe = conn->failsafe(onHi);
  seen.watch(*conn);
  conn->data.on("*", [&](const Message& m) { seen.add(m.topic + "/" + m.from.value_or("-") + "/" + std::to_string(m.bytes.size())); });
  auto client = relay.last();
  CHECK(client->hello()["v"] == 2);
  CHECK(client->hello()["token"] == "grant-token");
  CHECK_FALSE(client->hello().contains("ticket"));
  CHECK(client->hello()["sdk"] == "cpp/" DROIDHUB_VERSION);
  CHECK(client->head.find("GET /v1/connect?room=room_1 HTTP/1.1\r\n") == 0);
  CHECK(client->head.find("\r\nHost: 127.0.0.1:" + std::to_string(relay.port) + "\r\n") != std::string::npos);
  // What came before connect() returned reaches a handler added right after, in order with who left since.
  CHECK(until([&] { return seen.all() == Strings{"hi/pilot/5", "bin/-/3", "left:pilot"}; }));
  CHECK((failsafe.reason() == FailsafeReason::SenderLeft));
  CHECK(conn->participants().empty());

  SendOptions lossy;
  lossy.reliable = false;
  lossy.to = Strings{"pilot"};
  conn->data.send("drive", R"({"l":1})", lossy);
  conn->data.send("blob", std::vector<std::uint8_t>{0, 1, 2});
  REQUIRE(until([&] { return client->messages().size() == 2; }));
  CHECK(client->messages()[0] ==
        Json{{"t", "data"}, {"topic", "drive"}, {"text", R"({"l":1})"}, {"to", {"pilot"}}, {"reliable", false}});
  CHECK(client->messages()[1] == Json{{"t", "data"}, {"topic", "blob"}, {"b64", "AAEC"}, {"reliable", true}});

  conn->onRefused([&](const Refusal& r) {
    std::lock_guard<std::mutex> lock(mu);
    refusals.push_back(r);
  });
  client->push({{"t", "refused"}, {"topic", "drive"}, {"code", "rate_limited"}, {"message", "Too fast."}});
  CHECK(until([&] {
    std::lock_guard<std::mutex> lock(mu);
    return refusals.size() == 1 && refusals[0].topic == "drive" && refusals[0].error.code() == "rate_limited";
  }));
  CHECK(codeOf([&] { conn->video.publish({10, 10}); }) == "insufficient_capability");
  CHECK(conn->video.streams().empty());

  const auto before = std::chrono::steady_clock::now();
  conn->disconnect();
  CHECK(std::chrono::steady_clock::now() - before < 500ms);
  CHECK(client->received().back() == Json{{"t", "leave"}});
  CHECK(until([&] { return seen.all().back() == "disconnected:client"; }));
  std::this_thread::sleep_for(400ms);
  CHECK(relay.count() == 1);
  CHECK(client->closed);
}

TEST_CASE("what was sent just before leaving still goes") {
  FakeRelay relay;
  auto conn = detail::joinRoom(grantFor(relay.url));
  for (int i = 0; i < 50; ++i) conn->data.send("log", std::string(10000, 'x'));
  conn.reset();
  CHECK(relay.last()->messages().size() == 50);
  CHECK(relay.last()->received().back() == Json{{"t", "leave"}});
}

TEST_CASE("refusals to join") {
  FakeRelay relay;
  auto says = [&](const char* code, int retry) {
    relay.answer([=](Client&) {
      return std::vector<Json>{{{"t", "error"}, {"code", code}, {"message", "No."}, {"retry", retry}}};
    });
  };
  says("room_full", 30);
  auto full = errorOf([&] { detail::joinRoom(grantFor(relay.url)); });
  REQUIRE(full);
  CHECK(full->code() == "room_full");
  CHECK(full->retryAfter() == 30);
  says("grant_rejected", 1);
  CHECK(codeOf([&] { detail::joinRoom(grantFor(relay.url)); }) == "connect_failed");

  const auto had = relay.count();
  relay.answer([=](Client& c) {
    if (c.n == static_cast<int>(had) + 1)
      return std::vector<Json>{{{"t", "error"}, {"code", "shutting_down"}, {"message", "Restarting."}, {"retry", 1}}};
    return std::vector<Json>{FakeRelay::ready(c)};
  });
  auto conn = detail::joinRoom(grantFor(relay.url));
  CHECK(relay.count() == had + 2);
  CHECK(relay.last()->hello()["token"] == "grant-token");  // asked again, with the same grant

  Grant none = grantFor(relay.url);
  none.dataKind.clear();
  auto refused = errorOf([&] { detail::joinRoom(none); });
  REQUIRE(refused);
  CHECK(refused->code() == "unsupported_transport");
  CHECK(refused->message().find("data service") != std::string::npos);
  Grant other = grantFor(relay.url);
  other.dataKind = "webtransport";
  CHECK(codeOf([&] { detail::joinRoom(other); }) == "unsupported_transport");
  for (const char* url : {"https://not-a-websocket", "ws://", "wss:///path", "ws://a b/", "", "ws://host:port:port/"})
    CHECK(codeOf([&] { detail::joinRoom(grantFor(url)); }) == "connect_failed");
}

TEST_CASE("nobody answers, or not with a WebSocket") {
  auto unreachable = errorOf([] { detail::joinRoom(grantFor("ws://127.0.0.1:9/"), nullptr, hurried()); });
  REQUIRE(unreachable);
  CHECK(unreachable->code() == "connect_failed");
  CHECK(unreachable->message().find("onnect") != std::string::npos);  // with the reason it gave last

  FakeRelay relay;
  auto why = [&](const std::string& reply) {
    relay.refuseHandshake(reply);
    auto e = errorOf([&] { detail::joinRoom(grantFor(relay.url), nullptr, hurried()); });
    return e ? e->message() : "";
  };
  CHECK(why("HTTP/1.1 503 Service Unavailable\r\n\r\n").find("503") != std::string::npos);
  CHECK(why("HTTP/1.1 101 Switching Protocols\r\nSec-WebSocket-Accept: wrong\r\n\r\n").find("isn't a WebSocket") !=
        std::string::npos);
}

namespace {
class LeftMedia : public detail::Media {
 public:
  explicit LeftMedia(std::atomic<int>& left) : left_(left) {}
  std::vector<std::shared_ptr<RemoteVideo>> videos() const override { return {}; }
  std::vector<std::shared_ptr<RemoteAudio>> sounds() const override { return {}; }
  std::shared_ptr<LocalVideo> publishVideo(const FrameSource&, const detail::VideoPlan&, const std::string&) override {
    return nullptr;
  }
  std::shared_ptr<LocalEncodedVideo> publishEncoded(const EncodedSource&, const detail::VideoPlan&,
                                                    const std::string&) override {
    return nullptr;
  }
  std::shared_ptr<LocalAudio> publishAudio(const AudioFormat&, const detail::AudioPlan&) override { return nullptr; }
  void disconnect() override { ++left_; }

 private:
  std::atomic<int>& left_;
};
}  // namespace

TEST_CASE("both halves join, or neither") {
  FakeRelay relay;
  std::atomic<int> left{0};
  Grant grant = grantFor(relay.url);
  grant.transportKind = "livekit";
  auto broken = errorOf([&] {
    detail::joinRoom(grant, [](const Grant&, const std::shared_ptr<detail::Core>&) -> std::unique_ptr<detail::Media> {
      std::this_thread::sleep_for(50ms);
      throw Error("connect_failed", "no media");
    });
  });
  REQUIRE(broken);
  CHECK(broken->message() == "no media");
  CHECK(relay.last()->received().back() == Json{{"t", "leave"}});

  auto media = [&](const Grant&, const std::shared_ptr<detail::Core>&) { return std::make_unique<LeftMedia>(left); };
  relay.answer([](Client&) {
    return std::vector<Json>{{{"t", "error"}, {"code", "room_full"}, {"message", "Full."}, {"retry", 30}}};
  });
  CHECK(codeOf([&] { detail::joinRoom(grant, media); }) == "room_full");
  CHECK(left == 1);

  // The relay ends it: the media is let go without the app doing anything.
  relay.answer([](Client& c) { return std::vector<Json>{FakeRelay::ready(c)}; });
  auto conn = detail::joinRoom(grant, media);
  relay.last()->push({{"t", "error"}, {"code", "removed"}, {"message", "Removed."}, {"retry", 1}});
  CHECK(until([&] { return left == 2; }));
  CHECK((conn->state() == ConnectionState::Disconnected));

  Grant unknown = grant;
  unknown.transportKind = "carrier-pigeon";
  CHECK(codeOf([&] { detail::joinRoom(unknown, media); }) == "unsupported_transport");
}

TEST_CASE("a connection that joined for data alone says why it can't publish") {
  FakeRelay relay;
  relay.answer([](Client& c) { return std::vector<Json>{FakeRelay::ready(c, {{"can", {"data.publish", "video.publish"}}})}; });
  auto conn = detail::joinRoom(grantFor(relay.url));
  CHECK(codeOf([&] { conn->video.publish({640, 480}); }) == "media_fixed");
}

// ------------------------------------------------------------ coming back

TEST_CASE("coming back after a drop, with the ticket") {
  FakeRelay relay;
  Seen seen;
  auto conn = detail::joinRoom(grantFor(relay.url));
  seen.watch(*conn);
  FailsafeOptions noTimer;
  noTimer.timeoutMs = 0;
  auto failsafe = conn->failsafe(noTimer);
  relay.last()->push({{"t", "data"}, {"topic", "drive"}, {"from", "pilot"}, {"text", "{}"}});
  REQUIRE(until([&] { return failsafe.active(); }));

  relay.answer([](Client& c) {
    return std::vector<Json>{FakeRelay::ready(c, {{"paused", {{"at", "2026-12-29T10:00:00Z"}, {"reason", "held"}}},
                                                  {"participants", Json::array({FakeRelay::participant("pilot")})}})};
  });
  relay.last()->drop();
  REQUIRE(until([&] { return conn->state() == ConnectionState::Reconnecting; }));
  CHECK(codeOf([&] { conn->data.send("t", "x"); }) == "not_connected");
  CHECK(until([&] { return failsafe.reason() == FailsafeReason::Reconnecting; }));
  REQUIRE(until([&] { return conn->state() == ConnectionState::Connected; }));
  CHECK(relay.last()->hello()["ticket"] == "ticket_1");
  CHECK_FALSE(relay.last()->hello().contains("token"));
  CHECK(until([&] { return seen.all() == Strings{"reconnecting", "joined:pilot", "paused:held", "reconnected"}; }));
  CHECK(codeOf([&] { conn->data.send("t", "x"); }) == "room_paused");

  // A relay that lost the room: the same, without a new connection.
  relay.last()->push({{"t", "link"}, {"state", "reconnecting"}});
  REQUIRE(until([&] { return conn->state() == ConnectionState::Reconnecting; }));
  CHECK(codeOf([&] { conn->data.send("t", "x"); }) == "not_connected");
  relay.last()->push({{"t", "link"}, {"state", "connected"}});
  REQUIRE(until([&] { return conn->state() == ConnectionState::Connected; }));
  CHECK(relay.count() == 2);

  // A relay shutting down: it moves to another with the newest ticket.
  relay.answer([](Client& c) { return std::vector<Json>{FakeRelay::ready(c)}; });
  relay.last()->push({{"t", "error"}, {"code", "shutting_down"}, {"message", "Restarting."}, {"retry", 1}});
  REQUIRE(until([&] { return relay.count() == 3 && conn->state() == ConnectionState::Connected; }));
  CHECK(relay.last()->hello()["ticket"] == "ticket_2");
  CHECK_FALSE(conn->paused());
  CHECK(conn->participants().empty());
}

TEST_CASE("LINK-4: what ends it for good") {
  for (const auto& ending : std::vector<std::pair<std::string, std::string>>{
            {"superseded", "superseded"},
            {"removed", "removed"},
            {"revoked", "removed"},
            {"room_closed", "room_closed"},
            {"grant_rejected", "network"}}) {
    const auto &code = ending.first, &reason = ending.second;
    CAPTURE(code);
    FakeRelay relay;
    Seen seen;
    auto conn = detail::joinRoom(grantFor(relay.url));
    seen.watch(*conn);
    relay.last()->push({{"t", "error"}, {"code", code}, {"message", code}, {"retry", 1}});
    relay.last()->hangUp = true;  // as the relay does, right after saying why
    std::this_thread::sleep_for(300ms);
    CHECK(seen.all() == Strings{"disconnected:" + reason});
    CHECK(relay.count() == 1);
    CHECK(codeOf([&] { conn->data.send("t", "x"); }) == "not_connected");
  }
}

TEST_CASE("a silent relay is a dead link, and trying ends in the end") {
  FakeRelay relay;
  Seen seen;
  auto conn = detail::joinRoom(grantFor(relay.url), nullptr, hurried());
  seen.watch(*conn);
  for (int i = 0; i < 6; ++i) {
    std::this_thread::sleep_for(100ms);
    relay.last()->push({{"t", "hb"}});
  }
  CHECK(seen.all().empty());  // a relay that's there says so
  relay.answer([](Client&) { return std::vector<Json>{}; });
  CHECK(until([&] { return seen.all() == Strings{"reconnecting"}; }));
  CHECK(until([&] { return conn->state() == ConnectionState::Disconnected; }));
  CHECK(until([&] { return seen.all() == Strings{"reconnecting", "disconnected:network"}; }));
  CHECK(relay.count() > 2);
}

TEST_CASE("leaving while the link is down doesn't wait for it") {
  auto relay = std::make_unique<FakeRelay>();
  auto conn = detail::joinRoom(grantFor(relay->url));
  relay->refuseHandshake("HTTP/1.1 503 Service Unavailable\r\n\r\n");
  relay->last()->drop();
  REQUIRE(until([&] { return conn->state() == ConnectionState::Reconnecting; }));
  const auto before = std::chrono::steady_clock::now();
  conn->disconnect();
  CHECK(std::chrono::steady_clock::now() - before < 500ms);
}

TEST_CASE("frames of every kind") {
  FakeRelay relay;
  Seen seen;
  auto conn = detail::joinRoom(grantFor(relay.url));
  conn->data.on("*", [&](const Message& m) { seen.add(m.topic + ":" + std::to_string(m.bytes.size())); });
  auto client = relay.last();
  client->raw(0x89, "ping");
  CHECK(until([&] { return client->pongs == 1; }));
  // In parts, with a ping in between, as a proxy may send it.
  const std::string whole = Json{{"t", "data"}, {"topic", "parts"}, {"from", "a"}, {"text", "hello"}}.dump();
  client->raw(0x01, whole.substr(0, 10));
  client->raw(0x89, "");
  client->raw(0x00, whole.substr(10, 5));
  client->raw(0x80, whole.substr(15));
  // Larger than one read, and with the longest kind of length.
  client->push({{"t", "data"}, {"topic", "large"}, {"from", "a"}, {"text", std::string(200000, 'x')}});
  CHECK(until([&] { return seen.all() == Strings{"parts:5", "large:200000"}; }));
  CHECK(client->pongs == 2);
  client->push({{"t", "something-new"}, {"x", 1}});  // ignored
  std::this_thread::sleep_for(30ms);
  CHECK(relay.count() == 1);

  // What makes no sense gets a new link, not a crash.
  for (const std::string& nonsense : {std::string("\x81\x03{x}", 5), std::string("\x81\x0c{\"t\":\"data\"}", 14),
                                      std::string("\x83\x00", 2), std::string("\x80\x00", 2), std::string("\xc1\x00", 2),
                                      std::string("\x81\x80", 2),
                                      std::string("\x81\x7f\x7f\xff\xff\xff\xff\xff\xff\xff", 10)}) {
    const auto had = relay.count();
    relay.last()->write(nonsense);
    REQUIRE(until([&] { return relay.count() == had + 1 && conn->state() == ConnectionState::Connected; }));
  }
}

// ------------------------------------------------------------- slow links

TEST_CASE("a link that's behind keeps only the newest lossy message per topic, and nothing out of order") {
  FakeRelay relay;
  auto conn = detail::joinRoom(grantFor(relay.url));
  auto client = relay.last();
  client->paused = true;
  SendOptions lossy;
  lossy.reliable = false;
  auto numbered = [](int i) {
    std::string s = std::to_string(100000 + i);
    return s + std::string(15000 - s.size(), ' ');
  };
  for (int i = 0; i < 2000; ++i) conn->data.send("stick", numbered(i), lossy);  // none of them waits
  SendOptions toOne = lossy;
  toOne.to = Strings{"a"};
  conn->data.send("stick", "to-one", toOne);
  client->paused = false;
  REQUIRE(until([&] {
    auto all = client->messages();
    return !all.empty() && all.back()["text"] == "to-one";
  }));
  std::vector<int> numbers;
  auto all = client->messages();
  for (auto& m : all)
    if (m["text"] != "to-one") numbers.push_back(std::stoi(m["text"].get<std::string>().substr(0, 6)));
  CHECK(std::is_sorted(numbers.begin(), numbers.end()));
  CHECK(numbers.back() == 101999);
  MESSAGE(numbers.size() << " of 2000 went");
  CHECK(numbers.size() < 1000);

  // A reliable message goes after what was sent before it.
  client->paused = true;
  for (int i = 0; i < 500; ++i) conn->data.send("stick", numbered(i), lossy);
  conn->data.send("stop", "now");
  client->paused = false;
  REQUIRE(until([&] { return client->messages().back()["topic"] == "stop"; }));
  all = client->messages();
  CHECK(all[all.size() - 2]["text"].get<std::string>().substr(0, 6) == "100499");
}

TEST_CASE("reliable messages wait for room on a full link, and stop waiting when it drops") {
  FakeRelay relay;
  auto conn = detail::joinRoom(grantFor(relay.url));
  auto client = relay.last();
  client->paused = true;
  std::atomic<int> sent{0};
  std::string failure;
  std::thread sender([&] {
    try {
      for (int i = 0; i < 1000; ++i) {
        conn->data.send("file", std::string(15000, 'x'));
        ++sent;
      }
    } catch (const Error& e) {
      failure = e.code();
    }
  });
  std::this_thread::sleep_for(300ms);
  const int held = sent;
  CHECK(held < 500);  // 1 MiB and what the system holds
  std::this_thread::sleep_for(100ms);
  CHECK(sent == held);
  client->paused = false;
  CHECK(until([&] { return sent > held + 100; }));
  client->drop();
  sender.join();
  CHECK((failure == "not_connected" || sent == 1000));
}
