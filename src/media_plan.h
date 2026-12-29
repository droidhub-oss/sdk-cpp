#pragma once

// How a connection publishes: the room's settings from its grant, with the
// options of one publish() call over them. The transport turns a plan into
// its own publish options. An unset field isn't set, which is how servers
// without media settings behave.

#include <optional>
#include <string>

#include "droidhub/types.h"

namespace droidhub::detail {

struct VideoPlan {
  std::optional<int> width;
  std::optional<int> height;
  std::optional<double> framerate;
  std::optional<double> maxBitrateKbps;
  /** Unset for "auto": the media engine's default codec. */
  std::optional<std::string> codec;
  std::optional<bool> simulcast;
  std::optional<std::string> priority;
};

struct AudioPlan {
  std::optional<double> maxBitrateKbps;
  std::optional<bool> stereo;
  std::optional<bool> dtx;
};

/** `grant` is the grant's media.video (or null). Throws Error("invalid_request") for a bad option. */
VideoPlan videoPlan(const Json& grant, const VideoOptions& options);
AudioPlan audioPlan(const Json& grant, const AudioOptions& options);

/** Math.round: halves go up. */
long long roundHalfUp(double value);

}  // namespace droidhub::detail
