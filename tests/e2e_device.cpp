// The device side of the end-to-end test (tests/e2e.py drives it): joins
// with a stream key, publishes a test pattern, and prints what it sees, one
// event per line, for the driver to check.
//
//   DROIDHUB_KEY=dh_sk_… DROIDHUB_BASE_URL=http://localhost:3100 droidhub_e2e_device

#include <droidhub/droidhub.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <thread>

using namespace droidhub;

namespace {
std::mutex outMu;
void say(const std::string& line) {
  std::lock_guard<std::mutex> lock(outMu);
  std::cout << line << std::endl;
}
std::string join(const std::vector<std::string>& v) {
  std::string s;
  for (auto& x : v) s += (s.empty() ? "" : ",") + x;
  return s;
}
}  // namespace

int main() {
  // What the handlers use outlives the connection.
  std::atomic<bool> running{true};
  std::atomic<int> videoFrames{0}, audioFrames{0};
  try {
    ClientOptions options;
    if (const char* base = std::getenv("DROIDHUB_BASE_URL")) options.baseUrl = base;
    DroidHub dh(std::getenv("DROIDHUB_KEY"), options);
    auto conn = dh.connect();
    say("joined " + conn->identity() + " can=" + join(conn->can()));

    FailsafeOptions safety;
    safety.topics = std::vector<std::string>{"drive"};
    safety.timeoutMs = 300;
    Failsafe failsafe = conn->failsafe(safety);
    failsafe.onStop([](FailsafeReason r) { say(std::string("stop ") + toString(r)); });
    failsafe.onResume([] { say("resume"); });
    // A second one with no timer: only the room and the link stop it (FS-4).
    FailsafeOptions noTimer;
    noTimer.topics = std::vector<std::string>{"drive"};
    noTimer.timeoutMs = 0;
    Failsafe hold = conn->failsafe(noTimer);
    hold.onStop([](FailsafeReason r) { say(std::string("hold-stop ") + toString(r)); });
    hold.onResume([] { say("hold-resume"); });

    conn->data.on("drive", [failsafe](const Message& m) {
      say("drive " + m.from.value_or("?") + " " + m.text() + " active=" + (failsafe.active() ? "1" : "0"));
    });
    conn->data.on("dh.hb", [](const Message&) { say("hb"); });
    auto& room = *conn;  // not the pointer: it can be null while it destroys the connection
    conn->data.on("cmd", [&room](const Message& m) {
      const std::string c = m.text();
      const std::string from = m.from.value_or("");
      say("cmd " + c + " from " + from);
      if (c == "call") {
        try {
          auto answer = room.rpc.call(from, "ack", Json{{"seq", 3}}, 3000).get();
          say("result ok seq=" + std::to_string(answer.value("seq", -1)));
        } catch (const Error& e) {
          say("result " + e.code());
        }
      } else if (c == "telemetry") {
        SendOptions lossy;
        lossy.reliable = false;
        room.data.sendJson("telemetry", {{"volts", 11.7}}, lossy);
      } else if (c == "send") {
        try {
          room.data.send("status", "hello");
          say("send ok");
        } catch (const Error& e) {
          say("send " + e.code());
        }
      }
    });
    conn->rpc.handle("battery", [](const Json&, const RpcContext& ctx) {
      say("battery asked by " + ctx.from);
      return Json{{"volts", 11.7}};
    });
    conn->rpc.handle("fail", [](const Json&, const RpcContext&) -> Json { throw Error("busy", "Calibrating."); });

    conn->onPaused([](const std::optional<PauseState>& p) {
      say(p ? "paused " + p->reason.value_or("-") : std::string("resumed"));
    });
    conn->onRefused([](const Refusal& r) { say("refused " + r.topic + " " + r.error.code()); });
    conn->onReconnecting([] { say("reconnecting"); });
    conn->onReconnected([] { say("reconnected"); });
    conn->onCapabilities([](const std::vector<std::string>& can) { say("can " + join(can)); });
    conn->onParticipantJoined([](const Participant& p) { say("joined-peer " + p.identity); });
    conn->onParticipantLeft([](const Participant& p) { say("left " + p.identity); });
    conn->onDisconnected([&](const std::string& reason) {
      say("disconnected " + reason);
      running = false;
    });

    conn->video.onStream([&](std::shared_ptr<RemoteVideo> v) {
      say("video-stream " + v->from() + " " + v->name());
      v->onFrame([&videoFrames](const VideoFrame& f) {
        if (++videoFrames == 5) say("video-frames " + std::to_string(f.width) + "x" + std::to_string(f.height));
      });
    });
    conn->audio.onStream([&](std::shared_ptr<RemoteAudio> a) {
      say("audio-stream " + a->from());
      a->onFrame([&audioFrames](const AudioFrame& f) {
        if (++audioFrames == 20) say("audio-frames " + std::to_string(f.sampleRate) + " " + std::to_string(f.channels));
      });
    });

    // A test pattern at 15 fps, as long as it may publish.
    std::shared_ptr<LocalVideo> camera;
    const auto can = conn->can();
    if (std::find(can.begin(), can.end(), "video.publish") != can.end()) {
      camera = conn->video.publish({320, 240});
      say("publishing " + camera->name());
    }
    VideoFrame frame;
    frame.width = 320;
    frame.height = 240;
    frame.data.assign(320 * 240 * 4, 0);
    for (int tick = 0; running; ++tick) {
      if (camera) {
        for (size_t i = 0; i < frame.data.size(); i += 4) {
          frame.data[i] = static_cast<uint8_t>(tick * 4);
          frame.data[i + 1] = static_cast<uint8_t>(i / 1280);
          frame.data[i + 3] = 255;
        }
        try {
          camera->pushFrame(frame);
        } catch (const Error& e) {
          say("frame " + e.code());
        }
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(66));
    }
    say("exit");
  } catch (const Error& e) {
    say("error " + e.code() + " " + e.what());
    return 1;
  }
  droidhub::shutdown();
  return 0;
}
