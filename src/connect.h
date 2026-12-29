#pragma once

#include <memory>

#include "droidhub/connection.h"

namespace droidhub::detail {

/** Join over LiveKit with this grant. Blocks until joined; throws Error("connect_failed"). */
std::unique_ptr<Connection> connectLiveKit(const Grant& grant);
/** Release the media engine, if it was started. */
void shutdownLiveKit();

}  // namespace droidhub::detail
