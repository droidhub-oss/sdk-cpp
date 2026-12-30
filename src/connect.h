#pragma once

// Joining a room: a data link for messages, who's there and permissions, and
// a media session for video and audio, when the grant has any. Neither knows
// about the other, so what carries the media can change on its own.

#include <functional>
#include <memory>

#include "core.h"
#include "droidhub/connection.h"
#include "link.h"
#include "media.h"

namespace droidhub::detail {

/** Joins a room's media and tells the Core about it. Blocks until joined; throws Error("connect_failed"). */
using JoinMedia = std::function<std::unique_ptr<Media>(const Grant&, const std::shared_ptr<Core>&)>;

/** Join the room a grant is for. Both parts are up when it returns, or neither is. */
std::unique_ptr<Connection> joinRoom(const Grant& grant, const JoinMedia& media = nullptr, LinkTimes times = {});

/** Over LiveKit. */
std::unique_ptr<Media> joinLiveKit(const Grant& grant, const std::shared_ptr<Core>& core);
/** Release the media engine, if it was started. */
void shutdownLiveKit();

}  // namespace droidhub::detail
