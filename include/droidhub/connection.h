#pragma once

#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "droidhub/error.h"
#include "droidhub/types.h"

namespace droidhub {

namespace detail {
class Core;
class Link;
class Media;
struct FailsafeImpl;
}  // namespace detail

// ---------------------------------------------------------------- media

/** Video this connection publishes from raw frames. */
class LocalVideo {
 public:
  virtual ~LocalVideo() = default;
  virtual const std::string& name() const = 0;
  /** Send one frame, at the size given at publish. Frames go out as fast as you push them. */
  virtual void pushFrame(const VideoFrame& frame) = 0;
  virtual void stop() = 0;
};

/** Video this connection publishes already compressed: your encoder's output goes out as is. */
class LocalEncodedVideo {
 public:
  virtual ~LocalEncodedVideo() = default;
  virtual const std::string& name() const = 0;
  /**
   * Send one complete access unit (for H.264, Annex B with start codes, and no
   * B-frames). Returns false when the media engine didn't take it. timestampUs
   * 0 means now. Viewers see nothing until a keyframe: send one first, and
   * whenever feedback() asks. Frames pushed together go out about 6 ms apart: this
   * waits that long, and takes at most about 150 frames a second. On an overloaded
   * machine a frame can still be dropped after this returns true. The picture then
   * holds still, and feedback() asks for a keyframe.
   */
  virtual bool pushFrame(const std::uint8_t* data, std::size_t size, bool keyframe, std::int64_t timestampUs = 0) = 0;
  bool pushFrame(const std::vector<std::uint8_t>& data, bool keyframe, std::int64_t timestampUs = 0) {
    return pushFrame(data.data(), data.size(), keyframe, timestampUs);
  }
  /**
   * What the network asks of your encoder since the last call: a keyframe, a
   * bitrate. Poll it before every frame. It asks for a keyframe when a viewer
   * joins and after a loss, and keeps asking until you send one.
   */
  virtual EncoderFeedback feedback() = 0;
  virtual void stop() = 0;
};

/** Sound this connection publishes. */
class LocalAudio {
 public:
  virtual ~LocalAudio() = default;
  /**
   * Send one frame, in the format given at publish (10 ms frames suit it best).
   * About a second of sound can wait to be sent; past that, this blocks until
   * there's room, so pushing faster than real time is paced for you.
   */
  virtual void pushFrame(const AudioFrame& frame) = 0;
  /** Stop sending sound without unpublishing. Frames pushed meanwhile are dropped. */
  virtual void mute() = 0;
  virtual void unmute() = 0;
  virtual bool muted() const = 0;
  virtual void stop() = 0;
};

/** Someone else's video. */
class RemoteVideo {
 public:
  virtual ~RemoteVideo() = default;
  /** The identity publishing it. */
  virtual const std::string& from() const = 0;
  virtual const std::string& name() const = 0;
  /**
   * Each frame as it arrives, converted to `format` (RGBA by default). Runs on
   * a media thread, one frame at a time: copy what you need and return. You get
   * the newest frame: older ones are skipped while a handler is busy, and when
   * several come at once.
   */
  virtual Off onFrame(std::function<void(const VideoFrame&)> handler, PixelFormat format = PixelFormat::Rgba) = 0;
};

/** Someone else's sound. */
class RemoteAudio {
 public:
  virtual ~RemoteAudio() = default;
  virtual const std::string& from() const = 0;
  /**
   * The sound as it arrives, as 16-bit PCM at the rate and channels it was
   * decoded at (usually 48000 Hz; each frame says). Runs on a media thread.
   */
  virtual Off onFrame(std::function<void(const AudioFrame&)> handler) = 0;
};

// ------------------------------------------------------------- failsafe

/**
 * Says when a device should stop moving. Input (data on the watched topics)
 * makes it active; it stops once per stop, for the first of: no input for
 * timeoutMs, the sender leaving, the room being paused, the link dropping. Only
 * new input makes it active again, never the room resuming or the link coming
 * back.
 */
class Failsafe {
 public:
  explicit Failsafe(std::shared_ptr<detail::FailsafeImpl> impl) : impl_(std::move(impl)) {}
  FailsafeState state() const;
  /** Why it stopped, while it's stopped. */
  std::optional<FailsafeReason> reason() const;
  bool active() const { return state() == FailsafeState::Active; }
  /** Stop the motors here. Runs on the connection's event thread. */
  Off onStop(std::function<void(FailsafeReason)> handler);
  Off onResume(std::function<void()> handler);
  /** Stop watching. */
  void close();

 private:
  std::shared_ptr<detail::FailsafeImpl> impl_;
};

// ----------------------------------------------------------- connection

/**
 * A live connection to a room. Handlers run on the connection's own event
 * thread, one at a time, in the order things happened, and so does a
 * failsafe's timer: while a handler blocks, nothing else is heard and no
 * failsafe can time out. Waiting on an RPC call's future inside a handler works,
 * but holds everything up until the answer: wait on a thread of your own when a
 * failsafe matters. Video and audio frames arrive on media threads instead.
 * Every method may be called from any thread. Ending the connection
 * (disconnect(), or destroying it) stops all of it; don't destroy a connection
 * from inside its own handler, and don't reach it through the unique_ptr that
 * owns it in one: while that pointer is destroying it, it may already be null.
 */
class Connection {
 public:
  Connection(std::shared_ptr<detail::Core> core, std::unique_ptr<detail::Link> link,
             std::unique_ptr<detail::Media> media);
  ~Connection();
  Connection(const Connection&) = delete;
  Connection& operator=(const Connection&) = delete;

  class DataApi {
   public:
    /**
     * Send on a topic. Needs data.publish. Fails with room_paused while the
     * room is paused, and not_connected while the link is down. Topics are 1 to
     * 128 characters (dh.… are reserved), payloads up to 15 KiB. Returns once
     * the message is in line; with more than 1 MiB waiting for a slow link, it
     * waits for room first.
     */
    void send(const std::string& topic, const std::string& payload, const SendOptions& options = {});
    void send(const std::string& topic, const std::vector<std::uint8_t>& payload, const SendOptions& options = {});
    void send(const std::string& topic, const char* payload, const SendOptions& options = {}) {
      send(topic, std::string(payload), options);
    }
    /** JSON, compact. */
    void sendJson(const std::string& topic, const Json& payload, const SendOptions& options = {});
    /** Receive one topic, or every topic with "*". */
    Off on(const std::string& topic, std::function<void(const Message&)> handler);

   private:
    friend class Connection;
    explicit DataApi(Connection& c) : c_(c) {}
    Connection& c_;
  };

  class RpcApi {
   public:
    /**
     * Call `method` on the connection named `identity`. The future holds the
     * answer, or throws Error: rpc_timeout after timeoutMs (default 10 s),
     * rpc_unknown_method, the handler's own code, not_connected, room_paused.
     */
    std::future<Json> call(const std::string& identity, const std::string& method, const Json& payload = nullptr,
                           std::optional<double> timeoutMs = std::nullopt);
    /** Answer `method` for anyone who calls it. One handler per method; a new one replaces the old. */
    Off handle(const std::string& method, RpcHandler handler);

   private:
    friend class Connection;
    explicit RpcApi(Connection& c) : c_(c) {}
    Connection& c_;
  };

  class VideoApi {
   public:
    /** Publish raw frames of this size; push each with pushFrame(). Needs video.publish. */
    std::shared_ptr<LocalVideo> publish(const FrameSource& source, const VideoOptions& options = {});
    /** Publish video your encoder already compressed, without re-encoding it. Needs video.publish. */
    std::shared_ptr<LocalEncodedVideo> publishEncoded(const EncodedSource& source, const VideoOptions& options = {});
    /** Video received so far that's still being published. Needs video.receive. */
    std::vector<std::shared_ptr<RemoteVideo>> streams() const;
    /** Someone's video arrived. */
    Off onStream(std::function<void(std::shared_ptr<RemoteVideo>)> handler);
    /** It stopped. */
    Off onEnded(std::function<void(std::shared_ptr<RemoteVideo>)> handler);

   private:
    friend class Connection;
    explicit VideoApi(Connection& c) : c_(c) {}
    Connection& c_;
  };

  class AudioApi {
   public:
    /** Publish sound in this format; push each frame with pushFrame(). Needs audio.publish. */
    std::shared_ptr<LocalAudio> publish(const AudioFormat& format, const AudioOptions& options = {});
    std::vector<std::shared_ptr<RemoteAudio>> streams() const;
    Off onStream(std::function<void(std::shared_ptr<RemoteAudio>)> handler);
    Off onEnded(std::function<void(std::shared_ptr<RemoteAudio>)> handler);

   private:
    friend class Connection;
    explicit AudioApi(Connection& c) : c_(c) {}
    Connection& c_;
  };

  DataApi data{*this};
  RpcApi rpc{*this};
  VideoApi video{*this};
  AudioApi audio{*this};

  std::string roomId() const;
  std::string identity() const;
  /** What this connection may do now; follows changes your server makes. */
  std::vector<std::string> can() const;
  ConnectionState state() const;
  /** Set while the room is paused: nobody can send data until it's resumed. */
  std::optional<PauseState> paused() const;
  /** How the room asks connections to publish, from its settings; null with servers that don't send it. */
  Json media() const;
  /** Everyone else in the room right now. */
  std::vector<Participant> participants() const;

  /**
   * For devices: say when to stop moving. Data on `topics` is input; it stops
   * after timeoutMs (default 500) without any, when its sender leaves, when
   * the room is paused and when the link drops. Messages still reach your
   * handlers: check active() to ignore input while stopped.
   */
  Failsafe failsafe(const FailsafeOptions& options = {});

  Off onParticipantJoined(std::function<void(const Participant&)> handler);
  Off onParticipantLeft(std::function<void(const Participant&)> handler);
  Off onParticipantUpdated(std::function<void(const Participant&)> handler);
  /** This connection's capabilities changed. */
  Off onCapabilities(std::function<void(const std::vector<std::string>&)> handler);
  /** The room was paused (since when and why) or resumed (nullopt). */
  Off onPaused(std::function<void(const std::optional<PauseState>&)> handler);
  /** A message you sent wasn't carried: the room was paused as it went out, say. */
  Off onRefused(std::function<void(const Refusal&)> handler);
  Off onReconnecting(std::function<void()> handler);
  Off onReconnected(std::function<void()> handler);
  /**
   * The connection ended for good: superseded (another connection took this
   * identity), removed, room_closed, server_shutdown, network or client. After
   * your own disconnect() it runs, and failsafes stop, without waiting for the
   * media engine to finish leaving.
   */
  Off onDisconnected(std::function<void(const std::string& reason)> handler);

  /** Leave the room. Returns once it has left. */
  void disconnect();

 private:
  /** Let go of the link and the media. Returns once that's done, whoever started it. */
  void release();

  std::shared_ptr<detail::Core> core_;
  std::unique_ptr<detail::Link> link_;
  std::unique_ptr<detail::Media> media_;
  std::once_flag released_;
};

}  // namespace droidhub
