// A rover: drives on "drive" commands, stops the moment they stop, answers
// "battery" calls and sends telemetry.
//
//   DROIDHUB_KEY=dh_sk_… ./rover            a stream key knows its room
//   DROIDHUB_KEY=dh_api_… ./rover room_… rover-1
//
// Send it {"l": 0.5, "r": 0.5} on "drive" from any DroidHub SDK.

#include <droidhub/droidhub.h>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <iostream>
#include <thread>

namespace {

std::atomic<bool> running{true};

void setMotors(double left, double right) { std::cout << "motors " << left << " " << right << std::endl; }

}  // namespace

int main(int argc, char** argv) {
  std::signal(SIGINT, [](int) { running = false; });
  std::signal(SIGTERM, [](int) { running = false; });

  int status = 0;
  try {
    droidhub::ClientOptions options;
    if (const char* base = std::getenv("DROIDHUB_BASE_URL")) options.baseUrl = base;
    droidhub::DroidHub dh(std::getenv("DROIDHUB_KEY"), options);

    std::unique_ptr<droidhub::Connection> conn;
    if (argc > 1) {
      droidhub::ConnectOptions join;
      if (argc > 2) join.identity = argv[2];
      conn = dh.room(argv[1]).connect(join);
    } else {
      conn = dh.connect();
    }
    std::cout << "joined " << conn->roomId() << " as " << conn->identity() << std::endl;

    // Stop the motors when commands stop: silence for 500 ms, the pilot
    // leaving, the room being paused, or the link dropping.
    droidhub::FailsafeOptions safety;
    safety.topics = std::vector<std::string>{"drive"};
    safety.timeoutMs = 500;
    droidhub::Failsafe failsafe = conn->failsafe(safety);
    failsafe.onStop([](droidhub::FailsafeReason why) {
      setMotors(0, 0);
      std::cout << "stopped: " << droidhub::toString(why) << std::endl;
    });

    // Its own copy of the handle: a handler can outlive what this block declares.
    conn->data.on("drive", [failsafe](const droidhub::Message& m) {
      if (!failsafe.active()) return;
      auto cmd = m.json();
      setMotors(cmd.value("l", 0.0), cmd.value("r", 0.0));
    });

    conn->rpc.handle("battery", [](const droidhub::Json&, const droidhub::RpcContext& ctx) {
      std::cout << "battery asked by " << ctx.from << std::endl;
      return droidhub::Json{{"volts", 11.7}};
    });

    conn->onPaused([](const std::optional<droidhub::PauseState>& p) {
      std::cout << (p ? "paused: " + p->reason.value_or("no reason") : std::string("resumed")) << std::endl;
    });
    conn->onDisconnected([](const std::string& reason) {
      std::cout << "disconnected: " << reason << std::endl;
      running = false;
    });

    droidhub::SendOptions lossy;
    lossy.reliable = false;
    while (running) {
      std::this_thread::sleep_for(std::chrono::seconds(1));
      if (conn->state() != droidhub::ConnectionState::Connected || conn->paused()) continue;
      try {
        conn->data.sendJson("telemetry", {{"volts", 11.7}, {"moving", failsafe.active()}}, lossy);
      } catch (const droidhub::Error& e) {
        std::cerr << "telemetry: " << e.code() << std::endl;
      }
    }
  } catch (const droidhub::Error& e) {
    std::cerr << e.code() << ": " << e.what() << std::endl;
    status = 1;
  }
  droidhub::shutdown();  // the connection is gone by now
  return status;
}
