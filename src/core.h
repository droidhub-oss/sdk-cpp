#pragma once

// What every transport's connection keeps the same way: its capabilities,
// the room's e-stop, the link state, events, data routing, RPC and failsafes.
// The transport calls in from its own threads; app handlers run on the
// Core's event thread.

#include <atomic>
#include <cstdint>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "dispatcher.h"
#include "droidhub/connection.h"
#include "hub.h"

namespace droidhub::detail {

class Transport;
struct FailsafeImpl;

inline constexpr const char* RpcTopic = "dh.rpc";
inline constexpr const char* ReservedTopicPrefix = "dh.";
inline constexpr std::size_t MaxPayloadBytes = 15 * 1024;
inline constexpr std::size_t MaxTopicLength = 128;
inline constexpr double DefaultRpcTimeoutMs = 10000;
/** The room-state version this SDK reads (droidhub.v in the room's metadata). */
inline constexpr int RoomStateVersion = 1;

bool isReservedTopic(const std::string& topic);

/** What the platform granted a connection, from its metadata; nullopt when it doesn't say. */
std::optional<std::vector<std::string>> grantedCan(const std::string& metadata);
Participant participantFrom(const std::string& identity, const std::string& name, const std::string& metadata);
/**
 * The e-stop the platform keeps in the room's metadata. A room state of a
 * version this SDK can't read counts as e-stopped: safe beats sorry.
 */
std::optional<Estop> estopFrom(const std::string& roomMetadata);

class Core : public std::enable_shared_from_this<Core> {
 public:
  explicit Core(const Grant& grant);
  ~Core();

  void setTransport(Transport* transport) { transport_ = transport; }

  // ---- what the app reads (any thread)
  std::string roomId() const { return roomId_; }
  std::string identity() const { return identity_; }
  Json media() const { return media_; }
  /** The name this connection's video is published under. */
  std::string videoName() const { return videoName_; }
  std::vector<std::string> can() const;
  bool has(const std::string& capability) const;
  ConnectionState state() const;
  std::optional<Estop> estop() const;

  // ---- what the app does (any thread)
  void send(const std::string& topic, const std::vector<std::uint8_t>& payload, const SendOptions& options);
  std::future<Json> call(const std::string& identity, const std::string& method, const Json& payload,
                         std::optional<double> timeoutMs);
  Off handle(const std::string& method, RpcHandler handler);
  Off onData(const std::string& topic, std::function<void(const Message&)> handler);
  Failsafe failsafe(const FailsafeOptions& options);
  void requireCapability(const std::string& capability) const;

  // ---- what the transport reports (its threads)
  void receive(Message message);
  /** This connection's own metadata changed (or was read at join). */
  void ownGrant(const std::string& metadata);
  void roomMetadata(const std::string& metadata, bool quiet = false);
  void link(ConnectionState state, const std::string& reason = "");
  void participantJoined(Participant p);
  void participantLeft(Participant p);
  void participantUpdated(Participant p);
  void videoStream(std::shared_ptr<RemoteVideo> video);
  void videoEnded(std::shared_ptr<RemoteVideo> video);
  void audioStream(std::shared_ptr<RemoteAudio> audio);
  void audioEnded(std::shared_ptr<RemoteAudio> audio);

  /** Stop the event thread and fail pending calls. */
  void close();

  // ---- events (handlers run on the event thread)
  Hub<const Participant&> joined, left, updated;
  Hub<const std::vector<std::string>&> capabilities;
  Hub<const std::optional<Estop>&> estopChanged;
  Hub<> reconnecting, reconnected;
  Hub<const std::string&> disconnected;
  Hub<std::shared_ptr<RemoteVideo>> videoStarted, videoStopped;
  Hub<std::shared_ptr<RemoteAudio>> audioStarted, audioStopped;
  /** Every data message (RPC and dh.* aside) before the app's handlers: the failsafes' input. */
  Hub<const Message&> input;

  Dispatcher& events() { return events_; }

  /**
   * The e-stop and the link as of the event being handled now: event thread
   * only. The getters above say the latest; these follow the events in order,
   * so a message that arrived while the room was e-stopped is judged as such
   * even if the clear has come in since.
   */
  bool safeForInput() const { return orderedState_ == ConnectionState::Connected && !orderedEstopped_; }
  ConnectionState orderedState() const { return orderedState_; }
  bool orderedEstopped() const { return orderedEstopped_; }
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
  void sendAllowed(const std::string& topic, const std::vector<std::uint8_t>& payload, const SendOptions& options);
  void deliver(const Message& message);
  void receiveRpc(const Message& message);
  void answer(const Json& request, const std::string& sender);
  void failCalls(const std::string& code, const std::string& message);

  const std::string roomId_;
  const std::string identity_;
  const Json media_;
  const std::string videoName_;
  Transport* transport_ = nullptr;

  mutable std::mutex mu_;
  std::vector<std::string> can_;
  std::optional<Estop> estop_;
  ConnectionState state_ = ConnectionState::Connected;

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
  bool orderedEstopped_ = false;

  std::atomic<bool> closed_{false};
  Dispatcher events_;
  /** RPC deadlines only: no app code runs here, so a handler waiting on a call can't block its own timeout. */
  Dispatcher timers_;
};

}  // namespace droidhub::detail
