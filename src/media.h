#pragma once

// Video and audio in one room, over one kind of transport (LiveKit today).
// Everything else about a connection is the Core's and the data link's.

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "droidhub/connection.h"
#include "media_plan.h"

namespace droidhub::detail {

/** The capabilities in a participant's metadata on the media server; nullopt when it doesn't say. */
std::optional<std::vector<std::string>> grantedCan(const std::string& metadata);
/** The name a participant's video goes by, from its metadata on the media server. */
std::optional<std::string> videoNameFrom(const std::string& metadata);

class Media {
 public:
  virtual ~Media() = default;

  /** Video and sound received so far that's still being published. */
  virtual std::vector<std::shared_ptr<RemoteVideo>> videos() const = 0;
  virtual std::vector<std::shared_ptr<RemoteAudio>> sounds() const = 0;

  virtual std::shared_ptr<LocalVideo> publishVideo(const FrameSource& source, const VideoPlan& plan,
                                                   const std::string& name) = 0;
  virtual std::shared_ptr<LocalEncodedVideo> publishEncoded(const EncodedSource& source, const VideoPlan& plan,
                                                            const std::string& name) = 0;
  virtual std::shared_ptr<LocalAudio> publishAudio(const AudioFormat& format, const AudioPlan& plan) = 0;

  /** This connection's capabilities changed: subscribe to what it may receive now, and only that. */
  virtual void capabilitiesChanged() {}

  /** Leave. No callbacks into the Core after this returns. */
  virtual void disconnect() = 0;
};

}  // namespace droidhub::detail
