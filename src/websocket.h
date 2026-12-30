#pragma once

// A WebSocket client (RFC 6455): text messages over one connection. libcurl
// opens the connection, so certificates and proxies work as they do for the
// API's requests; its own WebSocket support is missing from the versions most
// systems ship, so the protocol is here.

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <random>
#include <stdexcept>
#include <string>

namespace droidhub::detail {

/** The connection failed, or the server ended it. */
class WebSocketError : public std::runtime_error {
  using std::runtime_error::runtime_error;
};
/** The address makes no sense: trying again won't help. */
class BadAddress : public WebSocketError {
  using WebSocketError::WebSocketError;
};

/** Lets one thread wait for a socket and another one interrupt the wait. */
class Waiter {
 public:
  Waiter();
  ~Waiter();
  Waiter(const Waiter&) = delete;
  Waiter& operator=(const Waiter&) = delete;

  /** End the wait going on now, or the next one. From any thread. */
  void wake();

 private:
  friend class WebSocket;
  void* multi_;  // CURLM: its poll can be woken up, on every platform
};

/** One connection. Everything here belongs to one thread. */
class WebSocket {
 public:
  using Clock = std::chrono::steady_clock;

  /** Connect to a ws:// or wss:// address. Gives up after `timeout`, or soon after `stopped` says so. */
  WebSocket(const std::string& url, Waiter& waiter, std::chrono::milliseconds timeout, std::function<bool()> stopped);
  ~WebSocket();
  WebSocket(const WebSocket&) = delete;
  WebSocket& operator=(const WebSocket&) = delete;

  /** Put a text message in line. */
  void queue(const std::string& text) { frame(0x1, text); }
  /** Say goodbye: the server closes the connection once it has read everything before this. */
  void queueClose() { frame(0x8, std::string("\x03\xe8", 2)); }
  /** Bytes in line that haven't been handed to the system. */
  std::size_t unsent() const { return writing_.size() - written_ + next_.size(); }

  /**
   * Wait until something arrives, the connection takes more of what's in line,
   * the waiter is woken or `timeout` passes; then read and write what's possible.
   * A connection that broke says so on the next call, once what came before has
   * been received: a server says why it's closing, and closes.
   */
  void wait(std::chrono::milliseconds timeout);
  /** The next message that has arrived in full. */
  bool receive(std::string& message);
  /** When the server was last heard from. */
  Clock::time_point heard() const { return heard_; }

 private:
  void open(const std::string& url, std::chrono::milliseconds timeout, std::function<bool()> stopped);
  void handshake(const std::string& host, const std::string& target, Clock::time_point deadline,
                 const std::function<bool()>& stopped);
  void frame(std::uint8_t opcode, const std::string& payload);
  void read();
  void write();

  Waiter& waiter_;
  void* curl_ = nullptr;
  std::random_device random_;
  Clock::time_point heard_;

  // Two buffers: a TLS library that couldn't take a piece must be offered that same piece again.
  std::string writing_;
  std::size_t written_ = 0;
  std::string next_;

  std::string in_;
  std::size_t taken_ = 0;
  std::string parts_;
  bool partial_ = false;
  /** How the connection broke. */
  std::string lost_;
};

}  // namespace droidhub::detail
