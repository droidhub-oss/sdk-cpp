#pragma once

// Lets the media test follow a video's frames through the media engine. Not
// part of the public API, and not installed.

#include <cstdint>
#include <memory>

#include "droidhub/connection.h"

namespace livekit {
class Track;
}

namespace droidhub::detail {

/** The media engine's track, for its statistics. Null when it's gone. */
std::shared_ptr<livekit::Track> engineTrack(LocalEncodedVideo& video);
std::shared_ptr<livekit::Track> engineTrack(RemoteVideo& video);

/** What the SDK did with the frames the media engine gave it for the handlers. */
struct Handoff {
  std::uint64_t given = 0;
  std::uint64_t replaced = 0;  // a newer frame came before a handler was free
};
Handoff handoff(RemoteVideo& video);

}  // namespace droidhub::detail
