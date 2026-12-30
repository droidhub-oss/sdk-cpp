// Media through a real media server: tests/media.py starts one and runs this.
// A camera sends H.264 made by h264_pattern.h, two viewers count the frames
// that arrive (one joins late), then video and sound are published at the same
// moment, and sound is pushed faster than it plays. It connects with the public
// API; media_probe.h adds the media engine's own counts.
//
//   DROIDHUB_BASE_URL=http://127.0.0.1:… droidhub_media_test

#include <droidhub/droidhub.h>
#include <livekit/stats.h>
#include <livekit/track.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <future>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <variant>
#include <vector>

#include "h264_pattern.h"
#include "media_probe.h"

using namespace droidhub;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

namespace {

int failures = 0;

void check(bool ok, const std::string& what, const std::string& detail) {
  if (!ok) ++failures;
  std::cout << (ok ? "PASS " : "FAIL ") << what << "  (" << detail << ")" << std::endl;
}

long long msSince(Clock::time_point start) {
  return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
}

/** The numbers a viewer reads off the frames it gets. Outlives the viewer's connection. */
struct Seen {
  std::mutex mu;
  std::vector<std::uint32_t> numbers;
  bool rightSize = true;
  std::shared_ptr<RemoteVideo> video;

  void watch(Connection& conn) {
    conn.video.onStream([this](std::shared_ptr<RemoteVideo> stream) {
      {
        std::lock_guard<std::mutex> lock(mu);
        video = stream;
      }
      stream->onFrame(
          [this](const VideoFrame& frame) {
            std::lock_guard<std::mutex> lock(mu);
            if (frame.width != h264::Width || frame.height != h264::Height) {
              rightSize = false;
              return;
            }
            numbers.push_back(h264::Pattern::read(frame.data.data()));
          },
          PixelFormat::I420);
    });
  }
};

std::unique_ptr<Connection> join(const std::string& identity) {
  ClientOptions options;
  options.baseUrl = std::getenv("DROIDHUB_BASE_URL");
  return DroidHub("dh_sk_" + identity, options).connect();
}

/** The media engine's statistics for a track. */
std::vector<livekit::RtcStats> statistics(const std::shared_ptr<livekit::Track>& track) {
  if (!track) return {};
  try {
    auto answer = track->getStats();
    if (answer.wait_for(5s) == std::future_status::ready) return answer.get();
  } catch (const std::exception&) {
  }
  return {};
}

std::string sentBy(LocalEncodedVideo& video) {
  for (const auto& entry : statistics(detail::engineTrack(video)))
    if (auto* out = std::get_if<livekit::RtcOutboundRtpStats>(&entry.stats))
      return "encoder took " + std::to_string(out->outbound.frames_encoded) + ", sent " +
             std::to_string(out->outbound.frames_sent);
  return "no statistics from the camera";
}

/**
 * Follows the frames from the camera to a viewer's handler, so a failure says who
 * lost them. The SDK answers for every frame reaching the viewer, and for what it
 * does with the ones the media engine gives it. In between, the engine decodes
 * them, and when two are due at once it shows only the newer.
 */
void checkFrames(Seen& seen, const std::string& who, std::uint32_t joinedAt, std::uint32_t pushed,
                 const std::string& sent) {
  std::shared_ptr<RemoteVideo> video;
  {
    std::lock_guard<std::mutex> lock(seen.mu);
    video = seen.video;
  }
  std::uint64_t received = 0, decoded = 0;
  std::int64_t lost = 0;
  detail::Handoff handoff;
  if (video) {
    handoff = detail::handoff(*video);
    for (const auto& entry : statistics(detail::engineTrack(*video)))
      if (auto* in = std::get_if<livekit::RtcInboundRtpStats>(&entry.stats)) {
        received = in->inbound.frames_received;
        decoded = in->inbound.frames_decoded;
        lost = in->received.packets_lost;
      }
  }
  std::lock_guard<std::mutex> lock(seen.mu);
  const std::vector<std::uint32_t>& numbers = seen.numbers;
  std::cout << "COUNT " << who << ": pushed " << pushed << ", " << sent << "; received " << received << " (" << lost
            << " packets lost), decoded " << decoded << ", given to the SDK " << handoff.given << ", replaced by a newer one "
            << handoff.replaced << ", handled " << numbers.size() << std::endl;
  if (numbers.empty()) {
    check(false, who + " gets the encoded video", "nothing of " + std::to_string(pushed) + " frames");
    return;
  }
  const std::uint32_t first = numbers.front(), last = numbers.back();
  bool ordered = true;
  for (std::size_t i = 1; i < numbers.size(); ++i) ordered = ordered && numbers[i] > numbers[i - 1];
  const auto of = [](std::uint64_t part, std::uint64_t all) { return std::to_string(part) + " of " + std::to_string(all); };

  // Three seconds is far longer than a keyframe takes to be asked for and sent.
  check(first < joinedAt + 90, who + " gets a picture soon after joining",
        "joined at " + std::to_string(joinedAt) + ", first frame " + std::to_string(first));
  check(ordered && seen.rightSize && last < pushed, who + " gets the right frames, in order",
        std::to_string(first) + " to " + std::to_string(last));
  check(received >= pushed - first, who + " receives every frame from then on", of(received, pushed - first));
  check(numbers.size() + handoff.replaced == handoff.given, who + "'s handler gets each frame, or a newer one",
        of(numbers.size(), handoff.given) + ", " + std::to_string(handoff.replaced) + " replaced");
  // Not the SDK's doing, so apart from the rest.
  check(decoded * 10 >= received * 9, who + "'s media engine decodes what it receives", of(decoded, received));
  check(handoff.given * 2 >= decoded, who + "'s media engine shows each pair, or the newer of the two",
        of(handoff.given, decoded));
}

void encodedVideo() {
  constexpr std::uint32_t Frames = 300, LateAt = 150;
  Seen early, late;
  std::unique_ptr<Connection> lateViewer;
  auto camera = join("camera");
  auto viewer = join("viewer");
  early.watch(*viewer);

  auto video = camera->video.publishEncoded({Codec::H264, h264::Width, h264::Height});
  h264::Pattern pattern;
  std::uint32_t refused = 0, askedEarly = 0, askedLate = 0;
  std::uint64_t bitrate = 0;
  double framerate = 0;
  auto due = Clock::now();
  for (std::uint32_t n = 0; n < Frames; ++n) {
    if (n == LateAt) {
      lateViewer = join("late");
      late.watch(*lateViewer);
      due = Clock::now();
    }
    // Keyframes only when asked: without feedback(), nobody would ever see a picture.
    const EncoderFeedback feedback = video->feedback();
    if (feedback.keyframeRequested) ++(n < LateAt ? askedEarly : askedLate);
    if (feedback.targetBitrateBps) bitrate = *feedback.targetBitrateBps;
    if (feedback.framerate) framerate = *feedback.framerate;
    const bool keyframe = n == 0 || feedback.keyframeRequested;
    if (!video->pushFrame(pattern.frame(n, keyframe), keyframe)) ++refused;
    // Two at a time, the way encoders and networks deliver them: none may be lost.
    if (n % 2) std::this_thread::sleep_until(due += 66ms);
  }
  std::this_thread::sleep_for(500ms);

  check(refused == 0, "the media engine takes every encoded frame", std::to_string(refused) + " refused");
  check(askedEarly > 0 && askedLate > 0, "feedback() asks for a keyframe when a viewer joins, and when one joins late",
        std::to_string(askedEarly) + " and " + std::to_string(askedLate) + " times");
  check(bitrate > 0 && framerate > 0, "feedback() gives a bitrate and a framerate",
        std::to_string(bitrate) + " bps, " + std::to_string(framerate) + " fps");
  const std::string sent = sentBy(*video);
  checkFrames(early, "a viewer", 0, Frames, sent);
  checkFrames(late, "a late viewer", LateAt, Frames, sent);
}

/** Sound and encoded video published at the same moment: the video must keep its codec. */
void publishedTogether() {
  constexpr std::size_t Rounds = 8;
  std::array<std::atomic<int>, Rounds> frames{};
  auto viewer = join("watcher");
  viewer->video.onStream([&frames](std::shared_ptr<RemoteVideo> video) {
    auto& count = frames.at(std::stoul(video->from()));
    video->onFrame([&count](const VideoFrame&) { ++count; }, PixelFormat::I420);
  });
  std::size_t arrived = 0;
  for (std::size_t round = 0; round < Rounds; ++round) {
    auto camera = join(std::to_string(round));
    auto sound = std::async(std::launch::async, [&camera] { return camera->audio.publish({48000, 1}); });
    auto video = camera->video.publishEncoded({Codec::H264, h264::Width, h264::Height});
    auto mic = sound.get();
    h264::Pattern pattern;
    auto due = Clock::now();
    for (std::uint32_t n = 0; n < 150 && frames[round] < 5; ++n) {
      const bool keyframe = n == 0 || video->feedback().keyframeRequested;
      video->pushFrame(pattern.frame(n, keyframe), keyframe);
      due += 33ms;
      std::this_thread::sleep_until(due);
    }
    if (frames[round] >= 5) ++arrived;
  }
  check(arrived == Rounds, "encoded video published at the same time as sound arrives",
        std::to_string(arrived) + " of " + std::to_string(Rounds) + " times");
}

void sound() {
  std::atomic<int> heard{0};
  auto speaker = join("speaker");
  auto listener = join("listener");
  listener->audio.onStream([&heard](std::shared_ptr<RemoteAudio> audio) {
    audio->onFrame([&heard](const AudioFrame&) { ++heard; });
  });
  auto mic = speaker->audio.publish({48000, 1});
  for (int frameMs : {10, 20, 60, 100}) {
    AudioFrame frame;
    frame.samples.assign(static_cast<std::size_t>(48 * frameMs), 500);
    std::string error = "none";
    int pushed = 0;
    const int frames = 2500 / frameMs;
    const auto start = Clock::now();
    try {
      for (; pushed < frames; ++pushed) mic->pushFrame(frame);
    } catch (const Error& e) {
      error = e.code() + ": " + e.what();
    }
    const auto took = msSince(start);
    // 2.5 s of sound with a second of queue: the last 1.5 s has to wait its turn.
    check(pushed == frames && took >= 1000, std::to_string(frameMs) + " ms frames pushed too fast wait their turn",
          std::to_string(pushed) + " of " + std::to_string(frames) + " in " + std::to_string(took) + " ms, error " + error);
    std::this_thread::sleep_for(1200ms);
  }
  check(heard > 0, "the listener hears it", std::to_string(heard) + " frames");
}

}  // namespace

int main() {
  try {
    encodedVideo();
    publishedTogether();
    sound();
  } catch (const Error& e) {
    check(false, "no call fails", e.code() + ": " + e.what());
  }
  droidhub::shutdown();
  std::cout << (failures ? std::to_string(failures) + " failed" : std::string("all passed")) << std::endl;
  return failures ? 1 : 0;
}
