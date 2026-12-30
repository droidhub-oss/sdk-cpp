#include "connect.h"

namespace droidhub::detail {

namespace {

/** What a connection that joined for data alone has in place of media. */
class NoMedia final : public Media {
 public:
  std::vector<std::shared_ptr<RemoteVideo>> videos() const override { return {}; }
  std::vector<std::shared_ptr<RemoteAudio>> sounds() const override { return {}; }
  std::shared_ptr<LocalVideo> publishVideo(const FrameSource&, const VideoPlan&, const std::string&) override {
    refuse();
  }
  std::shared_ptr<LocalEncodedVideo> publishEncoded(const EncodedSource&, const VideoPlan&,
                                                    const std::string&) override {
    refuse();
  }
  std::shared_ptr<LocalAudio> publishAudio(const AudioFormat&, const AudioPlan&) override { refuse(); }
  void disconnect() override {}

 private:
  [[noreturn]] static void refuse() {
    throw Error("media_fixed", "This connection joined for data alone. Connect again to add video or audio.", 409);
  }
};

[[noreturn]] void cannotCarry(const char* what, const std::string& kind) {
  throw Error("unsupported_transport",
              std::string("This version of the DroidHub C++ SDK can't carry ") + what + " over \"" + kind + "\". Update it.");
}

}  // namespace

std::optional<std::vector<std::string>> grantedCan(const std::string& metadata) {
  const Json doc = Json::parse(metadata, nullptr, false);
  if (!doc.is_object() || !doc.contains("can") || !doc["can"].is_array()) return std::nullopt;
  std::vector<std::string> can;
  for (auto& c : doc["can"])
    if (c.is_string()) can.push_back(c.get<std::string>());
  return can;
}

std::optional<std::string> videoNameFrom(const std::string& metadata) {
  const Json doc = Json::parse(metadata, nullptr, false);
  if (!doc.is_object() || !doc.contains("camera") || !doc["camera"].is_string()) return std::nullopt;
  return doc["camera"].get<std::string>();
}

std::unique_ptr<Connection> joinRoom(const Grant& grant, const JoinMedia& join, LinkTimes times) {
  if (grant.dataKind.empty())
    throw Error("unsupported_transport",
                "This DroidHub server has no data service, which this version of the DroidHub C++ SDK needs.");
  if (grant.dataKind != "websocket") cannotCarry("data", grant.dataKind);
  const bool hasMedia = !grant.transportKind.empty();
  if (hasMedia && grant.transportKind != "livekit") cannotCarry("video and audio", grant.transportKind);

  auto core = std::make_shared<Core>(grant);
  auto link = std::make_unique<DataLink>(grant.dataUrl, grant.dataToken, *core, times);
  auto joined = link->open();
  std::unique_ptr<Media> media;
  try {
    if (hasMedia) media = join ? join(grant, core) : joinLiveKit(grant, core);
    else media = std::make_unique<NoMedia>();
    joined.get();
    if (core->state() == ConnectionState::Disconnected)
      throw Error("connect_failed", "The connection was closed while joining.");
  } catch (...) {
    link->close();
    if (media) media->disconnect();
    throw;
  }
  auto connection = std::make_unique<Connection>(core, std::move(link), std::move(media));
  core->start();
  return connection;
}

}  // namespace droidhub::detail
