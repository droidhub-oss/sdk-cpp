#pragma once

// DroidHub for C++: join a DroidHub room from a Linux robot (or any C++ app),
// send its cameras, take its commands, answer calls, and stop safely when the
// link drops. The same API as @droidhub/sdk and the Python SDK, in C++.

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "droidhub/connection.h"
#include "droidhub/error.h"
#include "droidhub/types.h"

#define DROIDHUB_VERSION "0.2.0"

namespace droidhub {

namespace detail {
class Http;
}

inline constexpr const char* DefaultBaseUrl = "https://platform.droidhub.cloud";

/**
 * Release the media engine. Call it at the end of main, once every connection
 * has been destroyed (or disconnect() has returned): one still open can't leave
 * its room properly. The process can't connect again afterwards. Without it the
 * engine notes that it wasn't shut down.
 */
void shutdown();

struct ClientOptions {
  /** Default: https://platform.droidhub.cloud. */
  std::string baseUrl;
  /** Retries for rate-limited requests (after their Retry-After) and for reads that failed in transit. 0: none. */
  int maxRetries = 2;
  /**
   * How long one request may take, answer included, in seconds. One that takes
   * longer fails with network_error (status 0), and only reads are retried.
   * Default 60; 0 for no limit. A negative value is refused with invalid_request.
   */
  double timeoutSeconds = 60;
};

class DroidHub;

/** A room, by id: `dh.room("room_…")`. */
class Room {
 public:
  /** The room. Needs rooms:read. */
  Json get() const;
  /** The grant to join, without joining: for handing to another process. */
  Grant grant(const ConnectOptions& options = {}) const;
  /**
   * Join the room. `identity` is required with an API key; a stream key
   * connects as its own identity. Blocks until joined; throws Error on failure.
   */
  std::unique_ptr<Connection> connect(const ConnectOptions& options = {}) const;
  /**
   * Pause the room: nobody can send data until it's resumed, and failsafes
   * stop. In force everywhere once this returns. Needs an API key with
   * rooms:write.
   */
  PauseState pause(const std::optional<std::string>& reason = std::nullopt) const;
  void resume() const;

 private:
  friend class DroidHub;
  Room(std::shared_ptr<detail::Http> http, std::string id) : http_(std::move(http)), id_(std::move(id)) {}
  std::string path() const;
  std::shared_ptr<detail::Http> http_;
  std::string id_;
};

/**
 * The DroidHub client. Give it either kind of key: an API key (dh_api_…)
 * acts for its organisation; a stream key (dh_sk_…) acts only inside the
 * room it was minted for. On a robot, use a stream key.
 *
 *     droidhub::DroidHub dh(std::getenv("DROIDHUB_KEY"));
 *     auto conn = dh.room(roomId).connect();
 */
class DroidHub {
 public:
  explicit DroidHub(const std::string& key, ClientOptions options = {});
  explicit DroidHub(const char* key, ClientOptions options = {}) : DroidHub(std::string(key ? key : ""), std::move(options)) {}

  /** Name a room. */
  Room room(const std::string& id) const { return Room(http_, id); }
  /**
   * Join the room a stream key was minted for, as its identity: what a robot
   * does. Like room(id).connect(), with the room found by whoami().
   */
  std::unique_ptr<Connection> connect(const ConnectOptions& options = {}) const;
  /** Create a room. Needs an API key with rooms:write. */
  Json createRoom(const std::string& name, const Json& extra = Json::object()) const;
  /** Every room in the organisation. Needs rooms:read. */
  std::vector<Json> listRooms() const;
  /** The key this client was made with, and what it can do. Any valid key can ask. */
  WhoAmI whoami() const;

 private:
  std::shared_ptr<detail::Http> http_;
};

}  // namespace droidhub
