#include "core.h"
#include "media.h"
#include "media_plan.h"

namespace droidhub {

namespace {
/** The room's settings for "video" or "audio"; null when the server didn't send any. */
Json mediaSettings(const detail::Core& core, const char* kind) {
  const Json media = core.media();
  return media.is_object() ? media.value(kind, Json(nullptr)) : Json(nullptr);
}
}  // namespace

Connection::Connection(std::shared_ptr<detail::Core> core, std::unique_ptr<detail::Link> link,
                       std::unique_ptr<detail::Media> media)
    : core_(std::move(core)), link_(std::move(link)), media_(std::move(media)) {
  core_->setLink(link_.get());
  core_->setMedia(media_.get());
  core_->onEnd([this] { release(); });
}

Connection::~Connection() {
  disconnect();
  core_->close();
  core_->setLink(nullptr);
  core_->setMedia(nullptr);
}

void Connection::disconnect() {
  // Say so first: leaving can take seconds, and a failsafe has to stop its device now.
  core_->end("client");
  release();
}

void Connection::release() {
  std::call_once(released_, [this] {
    link_->close();
    media_->disconnect();
  });
}

std::string Connection::roomId() const { return core_->roomId(); }
std::string Connection::identity() const { return core_->identity(); }
std::vector<std::string> Connection::can() const { return core_->can(); }
ConnectionState Connection::state() const { return core_->state(); }
std::optional<PauseState> Connection::paused() const { return core_->paused(); }
Json Connection::media() const { return core_->media(); }
std::vector<Participant> Connection::participants() const { return core_->participants(); }
Failsafe Connection::failsafe(const FailsafeOptions& options) { return core_->failsafe(options); }

Off Connection::onParticipantJoined(std::function<void(const Participant&)> h) { return core_->joined.on(std::move(h)); }
Off Connection::onParticipantLeft(std::function<void(const Participant&)> h) { return core_->left.on(std::move(h)); }
Off Connection::onParticipantUpdated(std::function<void(const Participant&)> h) {
  return core_->updated.on(std::move(h));
}
Off Connection::onCapabilities(std::function<void(const std::vector<std::string>&)> h) {
  return core_->capabilities.on(std::move(h));
}
Off Connection::onPaused(std::function<void(const std::optional<PauseState>&)> h) {
  return core_->pausedChanged.on(std::move(h));
}
Off Connection::onRefused(std::function<void(const Refusal&)> h) { return core_->refusals.on(std::move(h)); }
Off Connection::onReconnecting(std::function<void()> h) { return core_->reconnecting.on(std::move(h)); }
Off Connection::onReconnected(std::function<void()> h) { return core_->reconnected.on(std::move(h)); }
Off Connection::onDisconnected(std::function<void(const std::string&)> h) {
  return core_->disconnected.on(std::move(h));
}

// ------------------------------------------------------------------ data

void Connection::DataApi::send(const std::string& topic, const std::string& payload, const SendOptions& options) {
  c_.core_->send(topic, payload, true, options);
}

void Connection::DataApi::send(const std::string& topic, const std::vector<std::uint8_t>& payload,
                               const SendOptions& options) {
  c_.core_->send(topic, std::string(payload.begin(), payload.end()), false, options);
}

void Connection::DataApi::sendJson(const std::string& topic, const Json& payload, const SendOptions& options) {
  std::string text;
  try {
    text = payload.dump();
  } catch (const std::exception& e) {
    throw Error("invalid_request", std::string("That isn't JSON: ") + e.what());
  }
  send(topic, text, options);
}

Off Connection::DataApi::on(const std::string& topic, std::function<void(const Message&)> handler) {
  return c_.core_->onData(topic, std::move(handler));
}

// ------------------------------------------------------------------- RPC

std::future<Json> Connection::RpcApi::call(const std::string& identity, const std::string& method,
                                           const Json& payload, std::optional<double> timeoutMs) {
  return c_.core_->call(identity, method, payload, timeoutMs);
}

Off Connection::RpcApi::handle(const std::string& method, RpcHandler handler) {
  return c_.core_->handle(method, std::move(handler));
}

// ----------------------------------------------------------------- video

std::shared_ptr<LocalVideo> Connection::VideoApi::publish(const FrameSource& source, const VideoOptions& options) {
  c_.core_->requireCapability(capability::VideoPublish);
  if (source.width <= 0 || source.height <= 0)
    throw Error("invalid_request", "Say the size of the frames you'll push: FrameSource{width, height}.");
  auto plan = detail::videoPlan(mediaSettings(*c_.core_, "video"), options);
  return c_.media_->publishVideo(source, plan, c_.core_->videoName());
}

std::shared_ptr<LocalEncodedVideo> Connection::VideoApi::publishEncoded(const EncodedSource& source,
                                                                        const VideoOptions& options) {
  c_.core_->requireCapability(capability::VideoPublish);
  if (source.width <= 0 || source.height <= 0)
    throw Error("invalid_request", "Say the size of the encoded video: EncodedSource{codec, width, height}.");
  VideoOptions own = options;
  own.codec.reset();  // the source's codec is the codec
  auto plan = detail::videoPlan(mediaSettings(*c_.core_, "video"), own);
  return c_.media_->publishEncoded(source, plan, c_.core_->videoName());
}

std::vector<std::shared_ptr<RemoteVideo>> Connection::VideoApi::streams() const { return c_.media_->videos(); }
Off Connection::VideoApi::onStream(std::function<void(std::shared_ptr<RemoteVideo>)> h) {
  return c_.core_->videoStarted.on(std::move(h));
}
Off Connection::VideoApi::onEnded(std::function<void(std::shared_ptr<RemoteVideo>)> h) {
  return c_.core_->videoStopped.on(std::move(h));
}

// ----------------------------------------------------------------- audio

std::shared_ptr<LocalAudio> Connection::AudioApi::publish(const AudioFormat& format, const AudioOptions& options) {
  c_.core_->requireCapability(capability::AudioPublish);
  if (format.sampleRate <= 0 || format.channels <= 0 || format.channels > 2)
    throw Error("invalid_request", "Say the sound's format: AudioFormat{sampleRate, channels (1 or 2)}.");
  auto plan = detail::audioPlan(mediaSettings(*c_.core_, "audio"), options);
  return c_.media_->publishAudio(format, plan);
}

std::vector<std::shared_ptr<RemoteAudio>> Connection::AudioApi::streams() const { return c_.media_->sounds(); }
Off Connection::AudioApi::onStream(std::function<void(std::shared_ptr<RemoteAudio>)> h) {
  return c_.core_->audioStarted.on(std::move(h));
}
Off Connection::AudioApi::onEnded(std::function<void(std::shared_ptr<RemoteAudio>)> h) {
  return c_.core_->audioStopped.on(std::move(h));
}

}  // namespace droidhub
