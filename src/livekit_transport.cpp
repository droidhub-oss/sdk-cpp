// LiveKit (WebRTC) from C++, through LiveKit's C++ SDK. The media engine
// calls the delegate on its own event thread, where a blocking call (sending
// data, publishing) would deadlock: everything here only reports to the Core,
// which runs the app's handlers on its own thread.

#include <livekit/livekit.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdlib>
#include <deque>
#include <thread>
#include <map>
#include <mutex>

#include "connect.h"
#include "droidhub/droidhub.h"
#include "core.h"
#include "media_plan.h"
#include "media_probe.h"
#include "transport.h"

namespace droidhub::detail {

namespace {

std::once_flag lkInit;
std::atomic<bool> initialized{false};

/**
 * On a Mac, the media engine writing to a TCP connection the server has closed
 * raises SIGPIPE, which ends the app without a message. Ignore it, unless the
 * app has already said what to do with it. On Linux the engine never raises it.
 */
void ignoreSigpipe() {
#ifdef __APPLE__
  struct sigaction current {};
  if (sigaction(SIGPIPE, nullptr, &current) == 0 && !(current.sa_flags & SA_SIGINFO) && current.sa_handler == SIG_DFL)
    std::signal(SIGPIPE, SIG_IGN);
#endif
}

void initLiveKit() {
  std::call_once(lkInit, [] {
    ignoreSigpipe();
    // DROIDHUB_RTC_LOG_LEVEL ("debug", "info"...) shows the media engine's own notes; by default only its warnings.
    livekit::LogLevel level = livekit::LogLevel::Warn;
    if (const char* env = std::getenv("DROIDHUB_RTC_LOG_LEVEL")) {
      std::string v = env;
      if (v == "trace") level = livekit::LogLevel::Trace;
      else if (v == "debug") level = livekit::LogLevel::Debug;
      else if (v == "info") level = livekit::LogLevel::Info;
      else if (v == "error") level = livekit::LogLevel::Error;
      else if (v == "off") level = livekit::LogLevel::Off;
    }
    livekit::initialize(level);
    initialized = true;
  });
}

/** LINK-4: the platform's reasons, never the transport's own. */
std::string reasonOf(livekit::DisconnectReason reason) {
  using R = livekit::DisconnectReason;
  switch (reason) {
    case R::ClientInitiated:
      return "client";
    case R::DuplicateIdentity:
      return "superseded";
    case R::ParticipantRemoved:
      return "removed";
    case R::RoomDeleted:
    case R::RoomClosed:
      return "room_closed";
    case R::ServerShutdown:
      return "server_shutdown";
    default:
      return "network";
  }
}

livekit::VideoBufferType bufferType(PixelFormat format) {
  switch (format) {
    case PixelFormat::Rgba:
      return livekit::VideoBufferType::RGBA;
    case PixelFormat::Bgra:
      return livekit::VideoBufferType::BGRA;
    case PixelFormat::Argb:
      return livekit::VideoBufferType::ARGB;
    case PixelFormat::Abgr:
      return livekit::VideoBufferType::ABGR;
    case PixelFormat::Rgb24:
      return livekit::VideoBufferType::RGB24;
    case PixelFormat::I420:
      return livekit::VideoBufferType::I420;
    case PixelFormat::Nv12:
      return livekit::VideoBufferType::NV12;
  }
  return livekit::VideoBufferType::RGBA;
}

/** Bytes a frame of this size and format takes. */
std::size_t frameBytes(PixelFormat format, int w, int h) {
  const std::size_t px = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
  const std::size_t chroma = static_cast<std::size_t>((w + 1) / 2) * static_cast<std::size_t>((h + 1) / 2);
  switch (format) {
    case PixelFormat::Rgb24:
      return px * 3;
    case PixelFormat::I420:
    case PixelFormat::Nv12:
      return px + 2 * chroma;
    default:
      return px * 4;
  }
}

livekit::VideoCodec codecOf(Codec codec) {
  switch (codec) {
    case Codec::H264:
      return livekit::VideoCodec::H264;
    case Codec::VP8:
      return livekit::VideoCodec::VP8;
    case Codec::VP9:
      return livekit::VideoCodec::VP9;
    case Codec::AV1:
      return livekit::VideoCodec::AV1;
  }
  return livekit::VideoCodec::H264;
}

livekit::TrackPublishOptions videoOptions(const VideoPlan& plan) {
  livekit::TrackPublishOptions options;
  options.source = livekit::TrackSource::SOURCE_CAMERA;
  if (plan.maxBitrateKbps) {
    livekit::VideoEncodingOptions encoding;
    encoding.max_bitrate = static_cast<std::uint64_t>(roundHalfUp(*plan.maxBitrateKbps * 1000));
    encoding.max_framerate = plan.framerate.value_or(30);  // the cap when only a bitrate is known
    options.video_encoding = encoding;
  }
  if (plan.codec) {
    const std::string& c = *plan.codec;
    options.video_codec = c == "vp8"   ? livekit::VideoCodec::VP8
                          : c == "vp9" ? livekit::VideoCodec::VP9
                          : c == "av1" ? livekit::VideoCodec::AV1
                                       : livekit::VideoCodec::H264;
  }
  if (plan.simulcast) options.simulcast = *plan.simulcast;
  if (plan.priority) {
    const std::string& p = *plan.priority;
    options.degradation_preference = p == "framerate"    ? livekit::DegradationPreference::MaintainFramerate
                                     : p == "resolution" ? livekit::DegradationPreference::MaintainResolution
                                                         : livekit::DegradationPreference::Balanced;
  }
  return options;
}

Participant toParticipant(const livekit::Participant& p) { return participantFrom(p.identity(), p.name(), p.metadata()); }

[[noreturn]] void rethrowAs(const char* code, const std::exception& e) { throw Error(code, e.what()); }

// ------------------------------------------------------------ local media

void unpublish(const std::weak_ptr<livekit::Room>& weak, const std::string& sid) {
  if (sid.empty()) return;
  auto room = weak.lock();
  if (!room) return;
  if (auto local = room->localParticipant().lock()) {
    try {
      local->unpublishTrack(sid);
    } catch (...) {
    }
  }
}

class LkLocalVideo final : public LocalVideo {
 public:
  LkLocalVideo(std::weak_ptr<livekit::Room> room, std::shared_ptr<livekit::VideoSource> source,
               std::shared_ptr<livekit::LocalVideoTrack> track, std::string name, int width, int height)
      : room_(std::move(room)), source_(std::move(source)), track_(std::move(track)), name_(std::move(name)),
        width_(width), height_(height) {}

  const std::string& name() const override { return name_; }

  void pushFrame(const VideoFrame& frame) override {
    if (frame.width != width_ || frame.height != height_)
      throw Error("invalid_request", "This video was published as " + std::to_string(width_) + "x" +
                                         std::to_string(height_) + "; push frames that size.");
    if (frame.data.size() < frameBytes(frame.format, frame.width, frame.height))
      throw Error("invalid_request", "The frame's data is smaller than its size and format need.");
    try {
      livekit::VideoFrame lk(frame.width, frame.height, bufferType(frame.format), frame.data);
      std::lock_guard<std::mutex> lock(mu_);
      source_->captureFrame(lk, frame.timestampUs);
    } catch (const Error&) {
      throw;
    } catch (const std::exception& e) {
      rethrowAs("invalid_request", e);
    }
  }

  void stop() override { unpublish(room_, track_ ? track_->sid() : ""); }

 private:
  std::weak_ptr<livekit::Room> room_;
  std::shared_ptr<livekit::VideoSource> source_;
  std::shared_ptr<livekit::LocalVideoTrack> track_;
  std::string name_;
  int width_, height_;
  std::mutex mu_;
};

/**
 * WebRTC drops a frame stamped with the same millisecond as the one before it, and one
 * its encoder thread hasn't picked up when the next arrives. After either, the engine
 * sends nothing until a keyframe. Encoders and networks often deliver frames together,
 * so keep them this far apart. LiveKit doesn't say when a frame was picked up, so on an
 * overloaded machine this makes a drop rare, not impossible.
 */
constexpr std::chrono::milliseconds EncodedFrameGap{5};

class LkLocalEncodedVideo final : public LocalEncodedVideo {
 public:
  LkLocalEncodedVideo(std::weak_ptr<livekit::Room> room, std::shared_ptr<livekit::EncodedVideoSource> source,
                      std::shared_ptr<livekit::LocalVideoTrack> track, std::string name)
      : room_(std::move(room)), source_(std::move(source)), track_(std::move(track)), name_(std::move(name)) {}

  const std::string& name() const override { return name_; }

  bool pushFrame(const std::uint8_t* data, std::size_t size, bool keyframe, std::int64_t timestampUs) override {
    if (!data || size == 0) throw Error("invalid_request", "An encoded frame can't be empty.");
    livekit::EncodedVideoSource::Frame frame;
    frame.is_keyframe = keyframe;
    frame.timestamp_us = timestampUs;
    frame.data.assign(data, data + size);
    try {
      std::lock_guard<std::mutex> lock(mu_);  // not safe for concurrent captures
      // In short sleeps: when the whole process is held up (a container out of CPU time),
      // one long sleep would be over before the encoder thread had its turn.
      constexpr std::chrono::nanoseconds nap = std::chrono::milliseconds(1);
      std::chrono::nanoseconds left = lastPush_ + EncodedFrameGap - std::chrono::steady_clock::now();
      for (; left.count() > 0; left -= nap) std::this_thread::sleep_for(std::min(left, nap));
      const bool taken = source_->captureFrame(frame);
      lastPush_ = std::chrono::steady_clock::now();
      return taken;
    } catch (const std::exception& e) {
      rethrowAs("invalid_request", e);
    }
  }

  EncoderFeedback feedback() override {
    EncoderFeedback out;
    try {
      auto fb = source_->takeFeedback();
      out.keyframeRequested = fb.keyframe_requested;
      if (fb.rate_control) {
        if (fb.rate_control->target_bitrate_bps) out.targetBitrateBps = fb.rate_control->target_bitrate_bps;
        if (fb.rate_control->framerate_fps > 0) out.framerate = fb.rate_control->framerate_fps;
      }
    } catch (...) {
    }
    return out;
  }

  void stop() override { unpublish(room_, track_ ? track_->sid() : ""); }

  std::shared_ptr<livekit::Track> media() const { return track_; }

 private:
  std::weak_ptr<livekit::Room> room_;
  std::shared_ptr<livekit::EncodedVideoSource> source_;
  std::shared_ptr<livekit::LocalVideoTrack> track_;
  std::string name_;
  std::mutex mu_;
  std::chrono::steady_clock::time_point lastPush_{};
};

/** How much sound waits to be sent before pushFrame() holds the caller back. */
constexpr int AudioQueueMs = 1000;

class LkLocalAudio final : public LocalAudio {
 public:
  LkLocalAudio(std::weak_ptr<livekit::Room> room, std::shared_ptr<livekit::AudioSource> source,
               std::shared_ptr<livekit::LocalAudioTrack> track, AudioFormat format)
      : room_(std::move(room)), source_(std::move(source)), track_(std::move(track)), format_(format) {}

  void pushFrame(const AudioFrame& frame) override {
    if (frame.sampleRate != format_.sampleRate || frame.channels != format_.channels)
      throw Error("invalid_request", "This audio was published as " + std::to_string(format_.sampleRate) + " Hz, " +
                                         std::to_string(format_.channels) + " channel(s); push frames in that format.");
    if (frame.samples.empty() || frame.samples.size() % static_cast<std::size_t>(frame.channels) != 0)
      throw Error("invalid_request", "An audio frame holds the same number of samples for every channel.");
    if (muted_) return;
    try {
      const auto perChannel = static_cast<int>(frame.samples.size() / static_cast<std::size_t>(frame.channels));
      livekit::AudioFrame lk(frame.samples, frame.sampleRate, frame.channels, perChannel);
      // With the queue full, a frame waits its own length for room. LiveKit gives up after
      // 20 ms by default, and then refuses the next frame because this one is still waiting.
      const int waitMs = static_cast<int>(perChannel * 1000LL / frame.sampleRate) + AudioQueueMs;
      std::lock_guard<std::mutex> lock(mu_);  // one frame waits at a time
      source_->captureFrame(lk, waitMs);
    } catch (const std::exception& e) {
      rethrowAs("invalid_request", e);
    }
  }

  void mute() override {
    muted_ = true;
    try {
      source_->clearQueue();
    } catch (...) {
    }
  }
  void unmute() override { muted_ = false; }
  bool muted() const override { return muted_; }
  void stop() override { unpublish(room_, track_ ? track_->sid() : ""); }

 private:
  std::weak_ptr<livekit::Room> room_;
  std::shared_ptr<livekit::AudioSource> source_;
  std::shared_ptr<livekit::LocalAudioTrack> track_;
  AudioFormat format_;
  std::mutex mu_;
  std::atomic<bool> muted_{false};
};

// ----------------------------------------------------------- remote media

/** Fans the media engine's one frame callback per track out to every handler. */
template <typename Frame, typename Format>
class Fanout {
 public:
  using Handler = std::function<void(const Frame&)>;
  struct Entry {
    std::uint64_t id;
    Handler fn;
    Format format;
  };

  /** Returns true when this is the first handler (register with the engine). */
  std::pair<std::uint64_t, bool> add(Handler fn, Format format) {
    std::lock_guard<std::mutex> lock(mu_);
    entries_.push_back({++next_, std::move(fn), format});
    return {next_, entries_.size() == 1};
  }
  /** Returns true when no handler is left (unregister). */
  bool remove(std::uint64_t id) {
    std::lock_guard<std::mutex> lock(mu_);
    for (auto it = entries_.begin(); it != entries_.end(); ++it) {
      if (it->id == id) {
        entries_.erase(it);
        return entries_.empty();
      }
    }
    return false;
  }
  std::vector<Entry> snapshot() {
    std::lock_guard<std::mutex> lock(mu_);
    return entries_;
  }

 private:
  std::mutex mu_;
  std::uint64_t next_ = 0;
  std::vector<Entry> entries_;
};

/**
 * Runs frame handlers on a thread of the SDK's own, never on the media
 * engine's reader thread: the engine joins a reader when a track goes away,
 * from its event thread, so a handler that waited on that thread (sending
 * data, publishing) would deadlock it. Keeps the newest `capacity` frames and
 * drops older ones a slow handler hasn't reached. Never joined: stop() only
 * tells it to finish, so it's safe to call from any thread.
 */
template <typename Raw>
class FrameWorker {
 public:
  explicit FrameWorker(std::size_t capacity) : s_(std::make_shared<Shared>()) { s_->capacity = capacity; }
  ~FrameWorker() { stop(); }
  FrameWorker(const FrameWorker&) = delete;
  FrameWorker& operator=(const FrameWorker&) = delete;

  void start(std::function<void(const Raw&)> deliver) {
    std::lock_guard<std::mutex> lock(s_->mu);
    if (s_->running || s_->stopped) return;
    s_->running = true;
    std::thread([s = s_, deliver = std::move(deliver)] {
      std::unique_lock<std::mutex> lock(s->mu);
      for (;;) {
        s->cv.wait(lock, [&] { return s->stopped || !s->queue.empty(); });
        if (s->stopped) return;
        Raw raw = std::move(s->queue.front());
        s->queue.pop_front();
        lock.unlock();
        deliver(raw);
        lock.lock();
      }
    }).detach();
  }

  bool running() const {
    std::lock_guard<std::mutex> lock(s_->mu);
    return s_->running && !s_->stopped;
  }

  void push(Raw raw) {
    {
      std::lock_guard<std::mutex> lock(s_->mu);
      if (!s_->running || s_->stopped) return;
      for (; s_->queue.size() >= s_->capacity; ++s_->replaced) s_->queue.pop_front();
      s_->queue.push_back(std::move(raw));
    }
    s_->cv.notify_one();
  }

  std::uint64_t replaced() const {
    std::lock_guard<std::mutex> lock(s_->mu);
    return s_->replaced;
  }

  void stop() {
    {
      std::lock_guard<std::mutex> lock(s_->mu);
      s_->stopped = true;
      s_->queue.clear();
    }
    s_->cv.notify_all();
  }

 private:
  struct Shared {
    std::mutex mu;
    std::condition_variable cv;
    std::deque<Raw> queue;
    std::size_t capacity = 1;
    std::uint64_t replaced = 0;
    bool running = false;
    bool stopped = false;
  };
  std::shared_ptr<Shared> s_;
};

/** A frame as the engine gave it, copied off its reader thread. */
struct RawVideo {
  int width = 0, height = 0;
  livekit::VideoBufferType type = livekit::VideoBufferType::I420;
  std::vector<std::uint8_t> data;
  std::int64_t timestampUs = 0;
};

class LkRemoteVideo final : public RemoteVideo, public std::enable_shared_from_this<LkRemoteVideo> {
 public:
  LkRemoteVideo(std::weak_ptr<livekit::Room> room, std::string from, std::string name, std::string trackName,
                std::weak_ptr<livekit::Track> media)
      : room_(std::move(room)), from_(std::move(from)), name_(std::move(name)), track_(std::move(trackName)),
        media_(std::move(media)) {}
  ~LkRemoteVideo() override { worker_.stop(); }

  const std::string& from() const override { return from_; }
  const std::string& name() const override { return name_; }

  /**
   * Register with the media engine. Must run inside the delegate's
   * onTrackSubscribed: the engine starts a track's frame reader right after
   * it, and only if a callback is registered by then.
   */
  void bind(livekit::Room& room) {
    std::weak_ptr<LkRemoteVideo> weak = shared_from_this();
    room.setOnVideoFrameCallback(from_, track_, [weak](const livekit::VideoFrame& frame, std::int64_t ts) {
      auto self = weak.lock();
      if (!self || !self->worker_.running()) return;  // nobody's listening: drop it here
      ++self->given_;
      RawVideo raw;
      raw.width = frame.width();
      raw.height = frame.height();
      raw.type = frame.type();
      raw.data.assign(frame.data(), frame.data() + frame.dataSize());
      raw.timestampUs = ts;
      self->worker_.push(std::move(raw));
    });
  }

  Off onFrame(std::function<void(const VideoFrame&)> handler, PixelFormat format) override {
    const std::uint64_t id = fanout_->add(std::move(handler), format).first;
    worker_.start([fanout = fanout_](const RawVideo& raw) { deliver(*fanout, raw); });
    std::weak_ptr<Fanout<VideoFrame, PixelFormat>> weak = fanout_;
    return [weak, id] {
      if (auto fanout = weak.lock()) fanout->remove(id);
    };
  }

  std::shared_ptr<livekit::Track> media() const { return media_.lock(); }
  Handoff counts() const { return {given_, worker_.replaced()}; }

  void end() {
    worker_.stop();
    if (auto room = room_.lock()) room->clearOnVideoFrameCallback(from_, track_);
  }

 private:
  static void deliver(Fanout<VideoFrame, PixelFormat>& fanout, const RawVideo& raw) {
    std::map<PixelFormat, VideoFrame> converted;
    for (auto& entry : fanout.snapshot()) {
      auto it = converted.find(entry.format);
      if (it == converted.end()) {
        VideoFrame out;
        out.width = raw.width;
        out.height = raw.height;
        out.format = entry.format;
        out.timestampUs = raw.timestampUs;
        try {
          if (raw.type == bufferType(entry.format)) {
            out.data = raw.data;
          } else {
            livekit::VideoFrame frame(raw.width, raw.height, raw.type, raw.data);
            livekit::VideoFrame c = frame.convert(bufferType(entry.format));
            out.data.assign(c.data(), c.data() + c.dataSize());
          }
        } catch (...) {
          continue;  // a format the engine can't convert to: skip this handler's frame
        }
        it = converted.emplace(entry.format, std::move(out)).first;
      }
      try {
        entry.fn(it->second);
      } catch (...) {
      }
    }
  }

  std::weak_ptr<livekit::Room> room_;
  std::string from_, name_, track_;
  std::shared_ptr<Fanout<VideoFrame, PixelFormat>> fanout_ = std::make_shared<Fanout<VideoFrame, PixelFormat>>();
  std::weak_ptr<livekit::Track> media_;
  std::atomic<std::uint64_t> given_{0};
  FrameWorker<RawVideo> worker_{1};  // latency first: only the newest frame waits
};

class LkRemoteAudio final : public RemoteAudio, public std::enable_shared_from_this<LkRemoteAudio> {
 public:
  LkRemoteAudio(std::weak_ptr<livekit::Room> room, std::string from, std::string trackName)
      : room_(std::move(room)), from_(std::move(from)), track_(std::move(trackName)) {}
  ~LkRemoteAudio() override { worker_.stop(); }

  const std::string& from() const override { return from_; }

  /** Like LkRemoteVideo::bind(): inside onTrackSubscribed. */
  void bind(livekit::Room& room) {
    std::weak_ptr<LkRemoteAudio> weak = shared_from_this();
    room.setOnAudioFrameCallback(from_, track_, [weak](const livekit::AudioFrame& frame) {
      auto self = weak.lock();
      if (!self || !self->worker_.running()) return;
      AudioFrame out;
      out.sampleRate = frame.sampleRate();
      out.channels = frame.numChannels();
      out.samples = frame.data();
      self->worker_.push(std::move(out));
    });
  }

  Off onFrame(std::function<void(const AudioFrame&)> handler) override {
    const std::uint64_t id = fanout_->add(std::move(handler), 0).first;
    worker_.start([fanout = fanout_](const AudioFrame& frame) {
      for (auto& entry : fanout->snapshot()) {
        try {
          entry.fn(frame);
        } catch (...) {
        }
      }
    });
    std::weak_ptr<Fanout<AudioFrame, int>> weak = fanout_;
    return [weak, id] {
      if (auto fanout = weak.lock()) fanout->remove(id);
    };
  }

  void end() {
    worker_.stop();
    if (auto room = room_.lock()) room->clearOnAudioFrameCallback(from_, track_);
  }

 private:
  std::weak_ptr<livekit::Room> room_;
  std::string from_, track_;
  std::shared_ptr<Fanout<AudioFrame, int>> fanout_ = std::make_shared<Fanout<AudioFrame, int>>();
  FrameWorker<AudioFrame> worker_{50};  // up to half a second of 10 ms frames
};

// -------------------------------------------------------------- transport

class LiveKitTransport final : public Transport, public livekit::RoomDelegate {
 public:
  LiveKitTransport(std::shared_ptr<Core> core, const Grant& grant)
      : core_(std::move(core)), identity_(grant.identity), room_(std::make_shared<livekit::Room>()) {}

  ~LiveKitTransport() override {
    disconnect();
    room_->setDelegate(nullptr);
  }

  void join(const Grant& grant) {
    room_->setDelegate(this);
    livekit::RoomOptions options;
    // The connection subscribes to each kind it may receive (capabilitiesChanged()).
    options.auto_subscribe = false;
    options.dynacast = false;
    options.other_sdks = "droidhub-cpp/" DROIDHUB_VERSION;
    bool ok = false;
    try {
      ok = room_->connect(grant.transportUrl, grant.transportToken, options);
    } catch (const std::exception& e) {
      throw Error("connect_failed", std::string("Couldn't join the room: ") + e.what());
    }
    if (!ok) throw Error("connect_failed", "Couldn't join the room.");
    // Take in the room's state as of the join.
    core_->roomMetadata(room_->roomInfo().metadata, true);
    if (auto local = room_->localParticipant().lock()) core_->ownGrant(local->metadata());
    {
      std::lock_guard<std::mutex> lock(mu_);
      for (auto& weak : room_->remoteParticipants()) {
        auto p = weak.lock();
        if (!p) continue;
        for (auto& entry : p->trackPublications()) publications_[entry.first] = {p->identity(), entry.second};
      }
    }
    subscriptions();
  }

  // ---- Transport

  void sendData(const std::string& topic, const std::vector<std::uint8_t>& data, const std::vector<std::string>& to,
                bool reliable) override {
    auto local = room_->localParticipant().lock();
    if (!local) throw Error("not_connected", "This connection has ended.");
    try {
      local->publishData(data, reliable, to, topic);
    } catch (const std::exception& e) {
      throw Error(core_->state() == ConnectionState::Disconnected ? "not_connected" : "send_failed", e.what());
    }
  }

  std::vector<Participant> participants() const override {
    std::vector<Participant> out;
    for (auto& weak : room_->remoteParticipants())
      if (auto p = weak.lock()) out.push_back(toParticipant(*p));
    return out;
  }

  std::vector<std::shared_ptr<RemoteVideo>> videos() const override {
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<std::shared_ptr<RemoteVideo>> out;
    for (auto& entry : videos_) out.push_back(entry.second);
    return out;
  }

  std::vector<std::shared_ptr<RemoteAudio>> sounds() const override {
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<std::shared_ptr<RemoteAudio>> out;
    for (auto& entry : sounds_) out.push_back(entry.second);
    return out;
  }

  std::shared_ptr<LocalVideo> publishVideo(const FrameSource& source, const VideoPlan& plan,
                                           const std::string& name) override {
    auto local = localOrThrow();
    try {
      auto src = std::make_shared<livekit::VideoSource>(source.width, source.height);
      auto track = livekit::LocalVideoTrack::createLocalVideoTrack(name, src);
      publishTrack(*local, track, videoOptions(plan));
      return std::make_shared<LkLocalVideo>(room_, src, track, name, source.width, source.height);
    } catch (const Error&) {
      throw;
    } catch (const std::exception& e) {
      rethrowAs("publish_failed", e);
    }
  }

  std::shared_ptr<LocalEncodedVideo> publishEncoded(const EncodedSource& source, const VideoPlan& plan,
                                                    const std::string& name) override {
    auto local = localOrThrow();
    try {
      auto src = std::make_shared<livekit::EncodedVideoSource>(codecOf(source.codec), source.width, source.height);
      auto track = livekit::LocalVideoTrack::createLocalVideoTrack(name, src);
      auto options = videoOptions(plan);
      options.video_codec = codecOf(source.codec);  // must match the source's
      options.simulcast = false;                   // one encoder, one layer
      // Without it LiveKit picks a real encoder, which takes the frames and sends nothing.
      options.video_encoder = livekit::VideoEncoderBackend::PreEncoded;
      publishTrack(*local, track, options);
      return std::make_shared<LkLocalEncodedVideo>(room_, src, track, name);
    } catch (const Error&) {
      throw;
    } catch (const std::exception& e) {
      rethrowAs("publish_failed", e);
    }
  }

  std::shared_ptr<LocalAudio> publishAudio(const AudioFormat& format, const AudioPlan& plan) override {
    auto local = localOrThrow();
    try {
      auto src = std::make_shared<livekit::AudioSource>(format.sampleRate, format.channels, AudioQueueMs);
      auto track = livekit::LocalAudioTrack::createLocalAudioTrack("audio", src);
      livekit::TrackPublishOptions options;
      options.source = livekit::TrackSource::SOURCE_MICROPHONE;
      if (plan.maxBitrateKbps) {
        livekit::AudioEncodingOptions encoding;
        encoding.max_bitrate = static_cast<std::uint64_t>(roundHalfUp(*plan.maxBitrateKbps * 1000));
        options.audio_encoding = encoding;
      }
      if (plan.dtx) options.dtx = *plan.dtx;
      publishTrack(*local, track, options);
      return std::make_shared<LkLocalAudio>(room_, src, track, format);
    } catch (const Error&) {
      throw;
    } catch (const std::exception& e) {
      rethrowAs("publish_failed", e);
    }
  }

  void capabilitiesChanged() override { subscriptions(); }

  void disconnect() override {
    if (left_.exchange(true)) return;
    try {
      room_->disconnect();
    } catch (...) {
    }
    std::map<std::string, std::shared_ptr<LkRemoteVideo>> videos;
    std::map<std::string, std::shared_ptr<LkRemoteAudio>> sounds;
    {
      std::lock_guard<std::mutex> lock(mu_);
      videos.swap(videos_);
      sounds.swap(sounds_);
      publications_.clear();
    }
    for (auto& v : videos) v.second->end();
    for (auto& s : sounds) s.second->end();
  }

  // ---- RoomDelegate (the media engine's event thread: report, never block)

  void onParticipantConnected(livekit::Room&, const livekit::ParticipantConnectedEvent& e) override {
    if (e.participant) core_->participantJoined(toParticipant(*e.participant));
  }

  void onParticipantDisconnected(livekit::Room&, const livekit::ParticipantDisconnectedEvent& e) override {
    if (!e.participant) return;
    {
      std::lock_guard<std::mutex> lock(mu_);
      for (auto it = publications_.begin(); it != publications_.end();)
        it = it->second.owner == e.participant->identity() ? publications_.erase(it) : std::next(it);
    }
    core_->participantLeft(toParticipant(*e.participant));
  }

  void onParticipantMetadataChanged(livekit::Room&, const livekit::ParticipantMetadataChangedEvent& e) override {
    if (!e.participant) return;
    if (e.participant->identity() == identity_) core_->ownGrant(e.new_metadata);
    else core_->participantUpdated(participantFrom(e.participant->identity(), e.participant->name(), e.new_metadata));
  }

  void onRoomMetadataChanged(livekit::Room&, const livekit::RoomMetadataChangedEvent& e) override {
    core_->roomMetadata(e.new_metadata);
  }

  void onReconnecting(livekit::Room&, const livekit::ReconnectingEvent&) override {
    core_->link(ConnectionState::Reconnecting);
  }
  void onReconnected(livekit::Room&, const livekit::ReconnectedEvent&) override {
    core_->link(ConnectionState::Connected);
  }
  void onDisconnected(livekit::Room&, const livekit::DisconnectedEvent& e) override {
    core_->link(ConnectionState::Disconnected, reasonOf(e.reason));
  }

  void onUserPacketReceived(livekit::Room&, const livekit::UserDataPacketEvent& e) override {
    Message m;
    m.topic = e.topic;
    // A newcomer's first messages can arrive before the room announces it, and the
    // media server then can't say who sent them: from stays unset.
    if (e.participant) m.from = e.participant->identity();
    m.bytes = e.data;
    core_->receive(std::move(m));
  }

  void onTrackPublished(livekit::Room&, const livekit::TrackPublishedEvent& e) override {
    if (!e.participant) return;
    // LiveKit's C++ SDK (1.15.0) hands over a moved-from, empty publication
    // here; the participant's own list has it, so take the ones we don't know.
    std::vector<std::shared_ptr<livekit::RemoteTrackPublication>> fresh;
    {
      std::lock_guard<std::mutex> lock(mu_);
      if (e.publication) {
        fresh.push_back(e.publication);
      } else {
        for (auto& entry : e.participant->trackPublications())
          if (entry.second && !publications_.count(entry.first)) fresh.push_back(entry.second);
      }
      for (auto& publication : fresh) publications_[publication->sid()] = {e.participant->identity(), publication};
    }
    for (auto& publication : fresh)
      if (wants(publication->kind())) setSubscribed(publication, true);
  }

  void onTrackUnpublished(livekit::Room&, const livekit::TrackUnpublishedEvent& e) override {
    if (!e.publication) return;
    std::lock_guard<std::mutex> lock(mu_);
    publications_.erase(e.publication->sid());
  }

  void onTrackSubscribed(livekit::Room& room, const livekit::TrackSubscribedEvent& e) override {
    if (!e.track || !e.publication || !e.participant) return;
    const std::string sid = e.publication->sid();
    const Participant owner = toParticipant(*e.participant);
    if (e.track->kind() == livekit::TrackKind::KIND_VIDEO) {
      std::string name = owner.video.value_or(e.publication->name().empty() ? "main" : e.publication->name());
      auto video = std::make_shared<LkRemoteVideo>(room_, owner.identity, name, e.publication->name(), e.track);
      {
        std::lock_guard<std::mutex> lock(mu_);
        if (videos_.count(sid)) return;
        videos_[sid] = video;
      }
      video->bind(room);
      core_->videoStream(video);
    } else if (e.track->kind() == livekit::TrackKind::KIND_AUDIO) {
      auto sound = std::make_shared<LkRemoteAudio>(room_, owner.identity, e.publication->name());
      {
        std::lock_guard<std::mutex> lock(mu_);
        if (sounds_.count(sid)) return;
        sounds_[sid] = sound;
      }
      sound->bind(room);
      core_->audioStream(sound);
    }
  }

  void onTrackUnsubscribed(livekit::Room&, const livekit::TrackUnsubscribedEvent& e) override {
    if (!e.publication) return;
    const std::string sid = e.publication->sid();
    std::shared_ptr<LkRemoteVideo> video;
    std::shared_ptr<LkRemoteAudio> sound;
    {
      std::lock_guard<std::mutex> lock(mu_);
      if (auto it = videos_.find(sid); it != videos_.end()) {
        video = it->second;
        videos_.erase(it);
      }
      if (auto it = sounds_.find(sid); it != sounds_.end()) {
        sound = it->second;
        sounds_.erase(it);
      }
    }
    if (video) {
      video->end();
      core_->videoEnded(video);
    }
    if (sound) {
      sound->end();
      core_->audioEnded(sound);
    }
  }

 private:
  struct Known {
    std::string owner;
    std::shared_ptr<livekit::RemoteTrackPublication> publication;
  };

  std::shared_ptr<livekit::LocalParticipant> localOrThrow() const {
    auto local = room_->localParticipant().lock();
    if (!local || core_->state() == ConnectionState::Disconnected)
      throw Error("not_connected", "This connection has ended.");
    return local;
  }

  /**
   * One at a time: LiveKit adds a track and then says which codec it's for, and an offer
   * made in between for another track settles on the wrong one. Encoded video then sends nothing.
   */
  void publishTrack(livekit::LocalParticipant& local, const std::shared_ptr<livekit::Track>& track,
                    const livekit::TrackPublishOptions& options) {
    std::lock_guard<std::mutex> lock(publishMu_);
    local.publishTrack(track, options);
  }

  bool wants(livekit::TrackKind kind) const {
    if (kind == livekit::TrackKind::KIND_VIDEO) return core_->has(capability::VideoReceive);
    if (kind == livekit::TrackKind::KIND_AUDIO) return core_->has(capability::AudioReceive);
    return false;
  }

  static void setSubscribed(const std::shared_ptr<livekit::RemoteTrackPublication>& publication, bool on) {
    try {
      publication->setSubscribed(on);
    } catch (...) {
    }
  }

  /** Subscribe to every track of a kind this connection may receive, and only those. */
  void subscriptions() {
    std::vector<std::shared_ptr<livekit::RemoteTrackPublication>> all;
    {
      std::lock_guard<std::mutex> lock(mu_);
      for (auto& entry : publications_) all.push_back(entry.second.publication);
    }
    for (auto& publication : all) {
      bool wanted = wants(publication->kind());
      if (wanted != publication->subscribed()) setSubscribed(publication, wanted);
    }
  }

  std::shared_ptr<Core> core_;
  const std::string identity_;
  std::shared_ptr<livekit::Room> room_;
  std::mutex publishMu_;
  mutable std::mutex mu_;
  std::map<std::string, Known> publications_;
  std::map<std::string, std::shared_ptr<LkRemoteVideo>> videos_;
  std::map<std::string, std::shared_ptr<LkRemoteAudio>> sounds_;
  std::atomic<bool> left_{false};
};

}  // namespace

std::shared_ptr<livekit::Track> engineTrack(LocalEncodedVideo& video) {
  auto* own = dynamic_cast<LkLocalEncodedVideo*>(&video);
  return own ? own->media() : nullptr;
}

std::shared_ptr<livekit::Track> engineTrack(RemoteVideo& video) {
  auto* own = dynamic_cast<LkRemoteVideo*>(&video);
  return own ? own->media() : nullptr;
}

Handoff handoff(RemoteVideo& video) {
  auto* own = dynamic_cast<LkRemoteVideo*>(&video);
  return own ? own->counts() : Handoff{};
}

void shutdownLiveKit() {
  if (initialized.exchange(false)) livekit::shutdown();
}

std::unique_ptr<Connection> connectLiveKit(const Grant& grant) {
  initLiveKit();
  auto core = std::make_shared<Core>(grant);
  auto transport = std::make_unique<LiveKitTransport>(core, grant);
  transport->join(grant);
  return std::make_unique<Connection>(core, std::move(transport));
}

}  // namespace droidhub::detail
