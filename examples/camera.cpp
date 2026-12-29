// A camera: publishes a moving test pattern at 30 fps. Swap testPattern() for
// your camera's frames (RGBA, BGRA, I420 or NV12), or use
// conn->video.publishEncoded() to send your encoder's H.264 as is.
//
//   DROIDHUB_KEY=dh_sk_… ./camera

#include <droidhub/droidhub.h>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <iostream>
#include <thread>

namespace {

std::atomic<bool> running{true};

droidhub::VideoFrame testPattern(int width, int height, int tick) {
  droidhub::VideoFrame frame;
  frame.width = width;
  frame.height = height;
  frame.format = droidhub::PixelFormat::Rgba;
  frame.data.resize(static_cast<size_t>(width) * height * 4);
  const int bar = (tick * 8) % width;
  for (int y = 0; y < height; ++y) {
    for (int x = 0; x < width; ++x) {
      uint8_t* p = &frame.data[(static_cast<size_t>(y) * width + x) * 4];
      bool lit = x >= bar && x < bar + 40;
      p[0] = lit ? 255 : static_cast<uint8_t>(x * 255 / width);
      p[1] = lit ? 255 : static_cast<uint8_t>(y * 255 / height);
      p[2] = lit ? 255 : 96;
      p[3] = 255;
    }
  }
  return frame;
}

}  // namespace

int main() {
  std::signal(SIGINT, [](int) { running = false; });
  std::signal(SIGTERM, [](int) { running = false; });

  int status = 0;
  try {
    droidhub::ClientOptions options;
    if (const char* base = std::getenv("DROIDHUB_BASE_URL")) options.baseUrl = base;
    droidhub::DroidHub dh(std::getenv("DROIDHUB_KEY"), options);
    auto conn = dh.connect();
    std::cout << "joined " << conn->roomId() << " as " << conn->identity() << std::endl;

    const int width = 1280, height = 720;
    auto video = conn->video.publish({width, height});
    std::cout << "publishing " << video->name() << std::endl;

    auto next = std::chrono::steady_clock::now();
    for (int tick = 0; running && conn->state() != droidhub::ConnectionState::Disconnected; ++tick) {
      video->pushFrame(testPattern(width, height, tick));
      next += std::chrono::milliseconds(33);
      std::this_thread::sleep_until(next);
    }
    video->stop();
  } catch (const droidhub::Error& e) {
    std::cerr << e.code() << ": " << e.what() << std::endl;
    status = 1;
  }
  droidhub::shutdown();  // the connection is gone by now
  return status;
}
