#include "media_plan.h"

#include <cmath>
#include <map>
#include <utility>

#include "droidhub/error.h"

namespace droidhub::detail {

namespace {

// Landscape size of each resolution.
const std::map<std::string, std::pair<int, int>>& resolutionSize() {
  static const std::map<std::string, std::pair<int, int>> sizes = {
      {"360p", {640, 360}},   {"480p", {854, 480}},   {"540p", {960, 540}},   {"720p", {1280, 720}},
      {"1080p", {1920, 1080}}, {"1440p", {2560, 1440}}, {"2160p", {3840, 2160}},
  };
  return sizes;
}

// Kbps at 30 fps for each resolution: the platform's "auto" bitrate.
const std::map<std::string, double>& videoKbps30() {
  static const std::map<std::string, double> kbps = {
      {"360p", 450}, {"480p", 600}, {"540p", 800}, {"720p", 1700}, {"1080p", 3000}, {"1440p", 5000}, {"2160p", 8000},
  };
  return kbps;
}

const std::map<std::string, double>& audioQualityKbps() {
  static const std::map<std::string, double> kbps = {
      {"speech", 24}, {"music", 48}, {"music_stereo", 64}, {"studio", 128}};
  return kbps;
}

const char* DefaultResolution = "720p";
const double DefaultFramerate = 30;

double framerateFactor(double fps) { return fps >= 60 ? 1.5 : fps >= 30 ? 1.0 : fps >= 24 ? 0.85 : 0.6; }

std::optional<double> autoKbps(const std::string& resolution, double framerate) {
  auto it = videoKbps30().find(resolution);
  if (it == videoKbps30().end()) return std::nullopt;
  return static_cast<double>(roundHalfUp(it->second * framerateFactor(framerate)));
}

void positive(const std::optional<double>& value, const char* field) {
  if (value && !(std::isfinite(*value) && *value > 0))
    throw Error("invalid_request", std::string(field) + ": use a number above 0.");
}

template <typename T>
std::optional<T> field(const Json& grant, const char* name) {
  if (!grant.is_object() || !grant.contains(name) || grant[name].is_null()) return std::nullopt;
  try {
    return grant[name].get<T>();
  } catch (...) {
    return std::nullopt;
  }
}

}  // namespace

long long roundHalfUp(double value) { return static_cast<long long>(std::floor(value + 0.5)); }

VideoPlan videoPlan(const Json& grant, const VideoOptions& options) {
  if (options.resolution && !resolutionSize().count(*options.resolution))
    throw Error("invalid_request", "resolution: use one of 360p, 480p, 540p, 720p, 1080p, 1440p, 2160p.");
  if (options.codec && *options.codec != "auto" && *options.codec != "h264" && *options.codec != "vp8" &&
      *options.codec != "vp9" && *options.codec != "av1")
    throw Error("invalid_request", "codec: use one of auto, h264, vp8, vp9, av1.");
  if (options.priority && *options.priority != "balanced" && *options.priority != "framerate" &&
      *options.priority != "resolution")
    throw Error("invalid_request", "priority: use one of balanced, framerate, resolution.");
  positive(options.framerate, "framerate");
  positive(options.maxBitrateKbps, "maxBitrateKbps");

  const bool hasGrant = grant.is_object();
  VideoPlan plan;
  auto grantResolution = field<std::string>(grant, "resolution");
  auto chosenResolution = options.resolution ? options.resolution : grantResolution;
  if (options.resolution) {
    auto size = resolutionSize().at(*options.resolution);
    plan.width = size.first;
    plan.height = size.second;
  } else if (hasGrant) {
    plan.width = field<int>(grant, "width");
    plan.height = field<int>(grant, "height");
  }
  auto grantFramerate = field<double>(grant, "framerate");
  plan.framerate = options.framerate ? options.framerate : grantFramerate;

  auto grantBitrate = field<double>(grant, "maxBitrateKbps");
  plan.maxBitrateKbps = options.maxBitrateKbps ? options.maxBitrateKbps : grantBitrate;
  if (!options.maxBitrateKbps && (options.resolution || options.framerate)) {
    // Scale the room's bitrate with the change, so its own bitrate keeps its proportion and "auto" stays "auto".
    auto target = autoKbps(chosenResolution.value_or(DefaultResolution), plan.framerate.value_or(DefaultFramerate));
    std::optional<double> before;
    if (grantResolution && grantFramerate) before = autoKbps(*grantResolution, *grantFramerate);
    if (target) {
      plan.maxBitrateKbps = grantBitrate && before && *before > 0
                                ? static_cast<double>(roundHalfUp(*grantBitrate * *target / *before))
                                : *target;
    }
  }

  auto codec = options.codec ? options.codec : field<std::string>(grant, "codec");
  if (codec && *codec != "auto") plan.codec = codec;
  plan.simulcast = options.simulcast ? options.simulcast : field<bool>(grant, "simulcast");
  plan.priority = options.priority ? options.priority : field<std::string>(grant, "priority");
  return plan;
}

AudioPlan audioPlan(const Json& grant, const AudioOptions& options) {
  if (options.quality && !audioQualityKbps().count(*options.quality))
    throw Error("invalid_request", "quality: use one of speech, music, music_stereo, studio.");
  AudioPlan plan;
  auto chosen = options.quality ? options.quality : field<std::string>(grant, "quality");
  plan.maxBitrateKbps =
      options.quality ? std::optional<double>(audioQualityKbps().at(*options.quality)) : field<double>(grant, "maxBitrateKbps");
  if (chosen) plan.stereo = *chosen == "music_stereo" || *chosen == "studio";
  plan.dtx = options.dtx ? options.dtx : field<bool>(grant, "dtx");
  return plan;
}

}  // namespace droidhub::detail
