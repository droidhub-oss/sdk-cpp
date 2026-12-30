#pragma once

// A connection's data link: the WebSocket that carries messages, who's in the
// room, permissions and the pause (droidhub-oss/data-relay, PROTOCOL.md). It
// comes back by itself after a drop, for up to a minute.

#include <chrono>
#include <condition_variable>
#include <deque>
#include <future>
#include <list>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "core.h"
#include "websocket.h"

namespace droidhub::detail {

/** A message as it goes out: `text` or `b64`, whichever is shorter once it's JSON. Throws Error for a bad topic. */
std::string dataFrame(const std::string& topic, const std::string& payload, bool text,
                      const std::optional<std::vector<std::string>>& to, bool reliable);

/** How long the link waits for things. The tests hurry it. */
struct LinkTimes {
  using Ms = std::chrono::milliseconds;
  /** Nothing from the relay for this long means the link is dead; it speaks every 3 s. */
  Ms silence{8000};
  /** How long a dropped connection can come back as itself. */
  Ms comeBack{60000};
  /** How long the first join may take, tries included. */
  Ms join{15000};
  Ms retry{250};
  Ms maxRetry{5000};
  /** How long leaving waits for the relay to hear it. */
  Ms goodbye{1000};
};

class DataLink final : public Link {
 public:
  DataLink(std::string url, std::string token, Core& core, LinkTimes times = {});
  /** Leaves, if it hasn't. */
  ~DataLink() override;

  /** Start joining. The future is ready once it has joined, or throws why the relay said no. */
  std::future<void> open();

  bool up() const override;
  void send(const std::string& topic, const std::string& payload, bool text,
            const std::optional<std::vector<std::string>>& to, bool reliable) override;
  /** Leave for good. Returns once the goodbye is out, so a process may exit right after. */
  void close() override;

 private:
  enum class Phase { Joining, Connected, Reconnecting, Ended };
  using Key = std::pair<std::string, std::vector<std::string>>;
  struct Ended;

  void run();
  /** One WebSocket, until it's gone. Throws Ended when that's for good. */
  void session();
  /** Take one frame. False when the relay let go of the connection and expects it back. */
  bool take(const std::string& text);
  void ready(const Json& frame);
  void refill(WebSocket& ws);
  void release();
  void end(const std::string& reason, const Error& joinError);

  const std::string url_;
  const std::string token_;
  Core& core_;
  const LinkTimes times_;
  Waiter waiter_;
  std::thread thread_;
  std::promise<void> joined_;

  mutable std::mutex mu_;
  std::condition_variable changed_;
  Phase phase_ = Phase::Joining;
  /** The relay is reachable but has lost the room for a moment. */
  bool roomLost_ = false;
  bool leaving_ = false;
  std::deque<std::string> out_;
  /** Bytes of messages that haven't left: in out_, and those the WebSocket is still sending. */
  std::size_t waiting_ = 0;
  std::size_t sending_ = 0;
  /** Lossy messages that wait for a slow link: the newest of each. */
  std::list<std::pair<Key, std::string>> held_;

  // The link's own thread only.
  std::string ticket_;
  bool everJoined_ = false;
};

}  // namespace droidhub::detail
