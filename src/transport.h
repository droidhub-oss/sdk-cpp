#pragma once

// What a transport (LiveKit today) does for a connection. The Core keeps
// everything else: capabilities, the e-stop, data routing, RPC, failsafes.

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "droidhub/connection.h"
#include "media_plan.h"

namespace droidhub::detail {

class Transport {
 public:
  virtual ~Transport() = default;

  /** Send one message. Blocks until the media engine takes it; throws Error when it won't. */
  virtual void sendData(const std::string& topic, const std::vector<std::uint8_t>& data,
                        const std::vector<std::string>& to, bool reliable) = 0;
  virtual std::vector<Participant> participants() const = 0;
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
