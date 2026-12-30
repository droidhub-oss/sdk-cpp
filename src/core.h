#pragma once

// The state of one connection, whatever carries it: capabilities, who's in the
// room, the pause, the link, events, data routing, RPC and failsafes. The data
// link feeds it, and so does the media session about video and audio, each from
// its own threads; app handlers run on the Core's event thread.

#include <atomic>
#include <cstdint>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "dispatcher.h"
#include "droidhub/connection.h"
#include "hub.h"

namespace droidhub::detail {

class Media;
struct FailsafeImpl;

inline constexpr const char* RpcTopic = "dh.rpc";
inline constexpr const char* ReservedTopicPrefix = "dh.";
inline constexpr std::size_t MaxPayloadBytes = 15 * 1024;
inline constexpr std::size_t MaxTopicLength = 128;
inline constexpr double DefaultRpcTimeoutMs = 10000;
/** Messages kept for an app that is still setting up its handlers. */
inline constexpr std::size_t MaxWaitingMessages = 1000;
/**
 * How long after connect() returns the first messages are handed over, so
 * handlers added right after it miss nothing.
 */
inline constexpr double SettleMs = 50;

bool isReservedTopic(const std::string& topic);

/** The room as it is at one moment. */
struct RoomSnapshot {
  std::vector<std::string> can;
  std::optional<PauseState> paused;
  std::vector<Participant> participants;
};

/** What carries a connection's data. */
class Link {
 public:
  virtual ~Link() = default;
  /** Whether a message can go out right now. */
  virtual bool up() const = 0;
  /** Send one; `text` when the payload is meant as text. The caller has checked that it may. */
  virtual void send(const std::string& topic, const std::string& payload, bool text,
                    const std::optional<std::vector<std::string>>& to, bool reliable) = 0;
  /** Leave. No calls into the Core after this returns. */
  virtual void close() = 0;
};

/** The two halves of a connection: it's up while both are. */
enum class Half { Data, Media };

class Core : public std::enable_shared_from_this<Core> {
 public:
  explicit Core(const Grant& grant);
  ~Core();

  /** What this connection sends through. Set before anything is sent, and until close(). */
  void setLink(Link* link) { link_ = link; }
  void setMedia(Media* media) { media_ = media; }
  /** Called once when the connection ends, on a thread of the Core's, to let go of what carries it. */
  void onEnd(std::function<void()> release);
  /** connect() is returning: hand over what came in meanwhile, in a moment. */
  void start() {
    timers_.after(SettleMs, [this] { settle(); });
  }
  /** Hand it over now. */
  void settle();

  // ---- what the app reads (any thread)
  std::string roomId() const { return roomId_; }
  std::string identity() const { return identity_; }
  Json media() const { return settings_; }
  /** The name this connection's video is published under. */
  std::string videoName() const { return videoName_; }
  std::vector<std::string> can() const;
  bool has(const std::string& capability) const;
  ConnectionState state() const;
  std::optional<PauseState> paused() const;
  std::vector<Participant> participants() const;

  // ---- what the app does (any thread)
  /** `text` when the payload is meant as text. */
  void send(const std::string& topic, const std::string& payload, bool text, const SendOptions& options);
  std::future<Json> call(const std::string& identity, const std::string& method, const Json& payload,
                         std::optional<double> timeoutMs);
  Off handle(const std::string& method, RpcHandler handler);
  Off onData(const std::string& topic, std::function<void(const Message&)> handler);
  Failsafe failsafe(const FailsafeOptions& options);
  void requireCapability(const std::string& capability) const;

  // ---- what the data link reports (its thread)
  /** The room as it is on joining, or on coming back: whatever changed meanwhile is announced. */
  void roomIs(const RoomSnapshot& room);
  void receive(Message message);
  void participantJoined(const Participant& p);
  void participantLeft(const Participant& p);
  void participantUpdated(const Participant& p);
  /** What the platform lets this connection do changed. */
  void granted(const std::vector<std::string>& can);
  void setPaused(const std::optional<PauseState>& paused);
  void refused(Refusal refusal);

  // ---- what the media session reports (its threads)
  /**
   * What the media server allows, when it says. A capability counts once both
   * agree, so onCapabilities() never announces something publish() would still
   * be refused; taking one away counts at once.
   */
  void mediaAllows(const std::optional<std::vector<std::string>>& can);
  void videoStream(std::shared_ptr<RemoteVideo> video);
  void videoEnded(std::shared_ptr<RemoteVideo> video);
  void audioStream(std::shared_ptr<RemoteAudio> audio);
  void audioEnded(std::shared_ptr<RemoteAudio> audio);

  // ---- what either half reports
  void linkState(Half half, ConnectionState state);
  /** The connection is over, both halves with it. */
  void end(const std::string& reason);

  /** Stop the event thread and fail pending calls. */
  void close();

  // ---- events (handlers run on the event thread)
  Hub<const Participant&> joined, left, updated;
  Hub<const std::vector<std::string>&> capabilities;
  Hub<const std::optional<PauseState>&> pausedChanged;
  Hub<const Refusal&> refusals;
  Hub<> reconnecting, reconnected;
  Hub<const std::string&> disconnected;
  Hub<std::shared_ptr<RemoteVideo>> videoStarted, videoStopped;
  Hub<std::shared_ptr<RemoteAudio>> audioStarted, audioStopped;
  /** Every data message (RPC and dh.* aside) before the app's handlers: the failsafes' input. */
  Hub<const Message&> input;

  Dispatcher& events() { return events_; }

  /**
   * The pause and the link as of the event being handled now: event thread
   * only. The getters above say the latest; these follow the events in order,
   * so a message that arrived while the room was paused is judged as such even
   * if it has been resumed since.
   */
  bool safeForInput() const { return orderedState_ == ConnectionState::Connected && !orderedPaused_; }
  ConnectionState orderedState() const { return orderedState_; }
  bool orderedPaused() const { return orderedPaused_; }
  bool closed() const { return closed_; }

 private:
  struct DataHandler {
    std::uint64_t id;
    std::string topic;
    std::shared_ptr<std::function<void(const Message&)>> fn;
  };
  struct PendingCall {
    std::string to;
    std::shared_ptr<std::promise<Json>> promise;
    std::uint64_t timer = 0;
  };

  /** The checks every send makes, RPC's own included. Throws Error. */
  void sendAllowed(const std::string& topic, const std::string& payload, bool text, const SendOptions& options);
  /**
   * Run this on the event thread, after everything told before it: a failsafe
   * must see a command before it sees its sender leave. Kept back until the app
   * has had its chance to add handlers.
   */
  void tell(Dispatcher::Task task, bool message = false);
  /** With mu_ held. */
  void pause(const std::optional<PauseState>& paused);
  /** With mu_ held: what this connection can do, from what both halves allow. */
  void settleCan();
  void deliver(const Message& message);
  void receiveRpc(const Message& message);
  void answer(const Json& request, const std::string& sender);
  void failCalls(const std::string& code, const std::string& message);

  const std::string roomId_;
  const std::string identity_;
  const Json settings_;
  const std::string videoName_;
  Link* link_ = nullptr;
  Media* media_ = nullptr;

  mutable std::mutex mu_;
  std::vector<std::string> can_;
  std::vector<std::string> granted_;
  std::optional<std::vector<std::string>> mediaCan_;
  std::optional<PauseState> paused_;
  /** Everyone else in the room; unset until it's joined. */
  std::optional<std::map<std::string, Participant>> roster_;
  ConnectionState state_ = ConnectionState::Connected;
  bool dataDown_ = false, mediaDown_ = false;
  std::function<void()> release_;

  std::mutex waitingMu_;
  /** What happened before the app could listen, in order; unset once it can. */
  std::optional<std::vector<Dispatcher::Task>> waiting_{std::in_place};

  std::mutex handlersMu_;
  std::uint64_t nextHandler_ = 0;
  std::vector<DataHandler> dataHandlers_;
  std::map<std::string, std::shared_ptr<RpcHandler>> rpcHandlers_;

  std::mutex callsMu_;
  std::map<std::string, PendingCall> calls_;

  /** The failsafes made on this connection: kept alive until it ends, whether or not the app keeps its handle. */
  std::mutex failsafesMu_;
  std::vector<std::shared_ptr<FailsafeImpl>> failsafes_;

  // Event thread only (see safeForInput()).
  ConnectionState orderedState_ = ConnectionState::Connected;
  bool orderedPaused_ = false;

  std::atomic<bool> closed_{false};
  Dispatcher events_;
  /** RPC deadlines, and letting go once it ends. No app code runs here, so a handler waiting on a call can't block its own timeout. */
  Dispatcher timers_;
};

}  // namespace droidhub::detail
