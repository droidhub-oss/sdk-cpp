#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "droidhub/error.h"

namespace droidhub {

using Json = nlohmann::json;

/** Unsubscribes a handler. Safe to call more than once, and after the connection ends. */
using Off = std::function<void()>;

/** What a connection may do. */
namespace capability {
inline constexpr const char* VideoPublish = "video.publish";
inline constexpr const char* VideoReceive = "video.receive";
inline constexpr const char* AudioPublish = "audio.publish";
inline constexpr const char* AudioReceive = "audio.receive";
inline constexpr const char* DataPublish = "data.publish";
}  // namespace capability

enum class ConnectionState { Connected, Reconnecting, Disconnected };
const char* toString(ConnectionState state);

/** Someone else in the room. */
struct Participant {
  std::string identity;
  std::optional<std::string> name;
  /** What the platform lets them do. */
  std::vector<std::string> can;
  /** The name of their video, when they publish one. */
  std::optional<std::string> video;
};

/** The room's pause: nobody can send data until it's resumed. */
struct PauseState {
  /** When it was paused (ISO 8601). */
  std::string at;
  std::optional<std::string> reason;
};

/** A message you sent that wasn't carried. */
struct Refusal {
  std::string topic;
  /** Why: room_paused, insufficient_capability, rate_limited and so on. */
  Error error;
};

/** A data message. */
struct Message {
  std::string topic;
  /** Who sent it, as the platform says; empty when a server sent it. */
  std::optional<std::string> from;
  std::vector<std::uint8_t> bytes;

  /** The payload as text (UTF-8). */
  std::string text() const { return std::string(bytes.begin(), bytes.end()); }
  /** The payload parsed as JSON. Throws Error("invalid_request") when it isn't. */
  Json json() const;
};

struct SendOptions {
  /** Only these identities receive it. Unset: everyone else in the room. */
  std::optional<std::vector<std::string>> to;
  /**
   * Every message arrives, in order. Turn it off for what the next message
   * replaces (a stream of positions): while a link is slow, only the newest
   * on each topic is kept.
   */
  bool reliable = true;
};

struct ConnectOptions {
  /** Required with an API key; a stream key connects as its own identity. */
  std::optional<std::string> identity;
  /** Default: everything the key allows (a stream key) or video.receive, audio.receive, data.publish (an API key). */
  std::optional<std::vector<std::string>> can;
  /** The name of this connection's video ("main" by default). */
  std::optional<std::string> video;
  /** What others see. */
  std::optional<std::string> name;
};

/** What it takes to join a room: where to connect, and the credentials. */
struct Grant {
  /** What carries data, who's there and permissions: "websocket". Empty when the server has no data service. */
  std::string dataKind;
  std::string dataUrl;
  std::string dataToken;
  /** What carries video and audio. Empty for a connection with neither. */
  std::string transportKind;
  std::string transportUrl;
  std::string transportToken;
  std::string roomId;
  std::string identity;
  std::vector<std::string> can;
  /** The name this connection's video is published under. */
  std::optional<std::string> video;
  /** Join before this; once joined, the connection lasts until it ends. */
  std::string expiresAt;
  /** How the room asks connections to publish (video and audio settings), or null. */
  Json media;
  /** The whole grant as the API sent it. */
  Json raw;
};

/** The key this client was made with, and what it can do. */
using WhoAmI = Json;

// ------------------------------------------------------------------ RPC

struct RpcContext {
  /** Who called. */
  std::string from;
};

/**
 * Answers one method. Return the result (any JSON); throw droidhub::Error to
 * fail with its code, or anything else to fail with rpc_error.
 */
using RpcHandler = std::function<Json(const Json& payload, const RpcContext& context)>;

// ------------------------------------------------------------ failsafe

enum class FailsafeState { Idle, Active, Stopped };
enum class FailsafeReason { Timeout, SenderLeft, Paused, Reconnecting, Disconnected };
const char* toString(FailsafeState state);
const char* toString(FailsafeReason reason);

struct FailsafeOptions {
  /** Topics that count as input. Unset (or containing "*"): every topic. */
  std::optional<std::vector<std::string>> topics;
  /** Stop after this long without input; 0 turns the timer off. */
  double timeoutMs = 500;
};

// --------------------------------------------------------------- video

/** How a raw frame's pixels are laid out. */
enum class PixelFormat { Rgba, Bgra, Argb, Abgr, Rgb24, I420, Nv12 };

/** One raw video frame. */
struct VideoFrame {
  int width = 0;
  int height = 0;
  PixelFormat format = PixelFormat::Rgba;
  std::vector<std::uint8_t> data;
  /** Capture time in microseconds; 0 for now. */
  std::int64_t timestampUs = 0;
};

/** The size of the frames you'll push. */
struct FrameSource {
  int width = 0;
  int height = 0;
};

enum class Codec { H264, VP8, VP9, AV1 };

/** Video your own encoder has already compressed (a camera's or a board's hardware H.264, say). */
struct EncodedSource {
  Codec codec = Codec::H264;
  int width = 0;
  int height = 0;
};

/**
 * Per-publish options over the room's own settings. Unset fields follow the
 * room. Changing the resolution or framerate without maxBitrateKbps scales
 * the bitrate with it.
 */
struct VideoOptions {
  /** "360p" "480p" "540p" "720p" "1080p" "1440p" "2160p". */
  std::optional<std::string> resolution;
  std::optional<double> framerate;
  std::optional<double> maxBitrateKbps;
  /** "auto" "h264" "vp8" "vp9" "av1". Ignored by publishEncoded(): the source says. */
  std::optional<std::string> codec;
  std::optional<bool> simulcast;
  /** What to keep when bandwidth drops: "balanced" "framerate" "resolution". */
  std::optional<std::string> priority;
};

/** What the network asks of your encoder right now (publishEncoded()). */
struct EncoderFeedback {
  /** Send a keyframe next. */
  bool keyframeRequested = false;
  /** Aim for this bitrate, when the network says. */
  std::optional<std::uint64_t> targetBitrateBps;
  std::optional<double> framerate;
};

// --------------------------------------------------------------- audio

struct AudioFormat {
  int sampleRate = 48000;
  int channels = 1;
};

/** 16-bit PCM, channels interleaved. */
struct AudioFrame {
  int sampleRate = 48000;
  int channels = 1;
  std::vector<std::int16_t> samples;
};

struct AudioOptions {
  /** "speech" "music" "music_stereo" "studio". */
  std::optional<std::string> quality;
  /** Send almost nothing during silence. */
  std::optional<bool> dtx;
};

}  // namespace droidhub
