#pragma once

// A stand-in for the relay: a real WebSocket server on this machine that
// accepts every hello unless told otherwise, and records what clients send.

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "droidhub/types.h"
#include "encoding.h"

namespace droidhub::testing {

/** One connection to the relay, from its side. */
class Client {
 public:
  Client(int fd, int n) : n(n), fd_(fd) {
#ifdef SO_NOSIGPIPE
    int one = 1;
    setsockopt(fd_, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
  }
  ~Client() { finish(); }
  /** Close it: with a reset after drop(), as a network failure looks. */
  void finish() {
    std::lock_guard<std::mutex> lock(writeMu_);
    if (fd_ >= 0) ::close(fd_);
    fd_ = -1;
  }

  void push(const Json& frame) { raw(0x81, frame.dump()); }
  /** A frame of any kind: its first byte, and what it carries. */
  void raw(std::uint8_t first, const std::string& payload) {
    std::string out(1, static_cast<char>(first));
    if (payload.size() < 126) {
      out += static_cast<char>(payload.size());
    } else if (payload.size() <= 0xffff) {
      out += '\x7e';
      out += static_cast<char>(payload.size() >> 8);
      out += static_cast<char>(payload.size() & 0xff);
    } else {
      out += '\x7f';
      for (int shift = 56; shift >= 0; shift -= 8)
        out += static_cast<char>(static_cast<std::uint64_t>(payload.size()) >> shift & 0xff);
    }
    write(out + payload);
  }
  void write(const std::string& bytes) {
    std::lock_guard<std::mutex> lock(writeMu_);
    for (std::size_t at = 0; at < bytes.size();) {
#ifdef MSG_NOSIGNAL
      const auto n = ::send(fd_, bytes.data() + at, bytes.size() - at, MSG_NOSIGNAL);
#else
      const auto n = ::send(fd_, bytes.data() + at, bytes.size() - at, 0);
#endif
      if (n <= 0) return;
      at += static_cast<std::size_t>(n);
    }
  }
  /** The connection is gone, as a network failure. */
  void drop() {
    linger now{1, 0};
    setsockopt(fd_, SOL_SOCKET, SO_LINGER, &now, sizeof now);
    dropped = true;
  }

  std::vector<Json> received() const {
    std::lock_guard<std::mutex> lock(mu_);
    return received_;
  }
  /** What it sent on topics. */
  std::vector<Json> messages() const {
    std::vector<Json> out;
    for (auto& f : received())
      if (f["t"] == "data") out.push_back(f);
    return out;
  }
  Json hello() const {
    auto all = received();
    return all.empty() ? Json(nullptr) : all.front();
  }

  const int n;
  std::string head;
  std::atomic<bool> dropped{false};
  /** Close the connection once it has been answered. */
  std::atomic<bool> hangUp{false};
  std::atomic<bool> closed{false};
  /** Stop reading: what it sends piles up on its side. */
  std::atomic<bool> paused{false};
  std::atomic<int> pongs{0};

 private:
  friend class FakeRelay;
  int fd_;
  std::mutex writeMu_;
  mutable std::mutex mu_;
  std::vector<Json> received_;
};

class FakeRelay {
 public:
  using Answer = std::function<std::vector<Json>(Client&)>;

  FakeRelay() {
    listener_ = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(listener_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    int small = 32 * 1024;  // so a client that isn't read from notices soon
    setsockopt(listener_, SOL_SOCKET, SO_RCVBUF, &small, sizeof small);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ::bind(listener_, reinterpret_cast<sockaddr*>(&addr), sizeof addr);
    ::listen(listener_, 8);
    socklen_t len = sizeof addr;
    getsockname(listener_, reinterpret_cast<sockaddr*>(&addr), &len);
    port = ntohs(addr.sin_port);
    url = "ws://127.0.0.1:" + std::to_string(port) + "/v1/connect?room=room_1";
    accepting_ = std::thread([this] { accept(); });
  }
  ~FakeRelay() {
    stop_ = true;
    accepting_.join();
    for (auto& t : serving_) t.join();
    ::close(listener_);
  }

  static Json ready(const Client& client, const Json& extra = Json::object()) {
    Json frame{{"t", "ready"},
               {"room", "room_1"},
               {"identity", "cam"},
               {"can", {"data.publish"}},
               {"paused", nullptr},
               {"participants", Json::array()},
               {"ticket", "ticket_" + std::to_string(client.n)}};
    frame.update(extra);
    return frame;
  }
  static Json participant(const std::string& identity, const Json& name = nullptr) {
    return Json{{"identity", identity}, {"name", name}, {"can", {"data.publish"}}, {"video", nullptr}};
  }

  void answer(Answer a) {
    std::lock_guard<std::mutex> lock(mu_);
    answer_ = std::move(a);
  }
  /** What it says to the WebSocket handshake, instead of 101. */
  void refuseHandshake(std::string reply) {
    std::lock_guard<std::mutex> lock(mu_);
    handshake_ = std::move(reply);
  }
  std::size_t count() const {
    std::lock_guard<std::mutex> lock(mu_);
    return clients_.size();
  }
  std::shared_ptr<Client> last() const {
    std::lock_guard<std::mutex> lock(mu_);
    return clients_.empty() ? nullptr : clients_.back();
  }

  std::string url;
  int port = 0;

 private:
  void accept() {
    while (!stop_) {
      pollfd p{listener_, POLLIN, 0};
      if (poll(&p, 1, 5) <= 0) continue;
      const int fd = ::accept(listener_, nullptr, nullptr);
      if (fd < 0) continue;
      std::lock_guard<std::mutex> lock(mu_);
      auto client = std::make_shared<Client>(fd, static_cast<int>(clients_.size()) + 1);
      clients_.push_back(client);
      serving_.emplace_back([this, client] {
        serve(*client);
        client->finish();
        client->closed = true;
      });
    }
  }

  void serve(Client& c) {
    std::string in;
    bool open = false;
    while (!stop_ && !c.dropped && !c.hangUp) {
      if (c.paused) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        continue;
      }
      pollfd p{c.fd_, POLLIN, 0};
      if (poll(&p, 1, 2) <= 0) continue;
      char buffer[16384];
      const auto n = ::recv(c.fd_, buffer, sizeof buffer, 0);
      if (n <= 0) return;
      in.append(buffer, static_cast<std::size_t>(n));
      if (!open) {
        const auto end = in.find("\r\n\r\n");
        if (end == std::string::npos) continue;
        c.head = in.substr(0, end + 2);
        in.erase(0, end + 4);
        std::string refusal;
        {
          std::lock_guard<std::mutex> lock(mu_);
          refusal = handshake_;
        }
        if (!refusal.empty()) {
          c.write(refusal);
          return;
        }
        const std::string name = "Sec-WebSocket-Key: ";
        const auto at = c.head.find(name) + name.size();
        const auto key = c.head.substr(at, c.head.find("\r\n", at) - at);
        c.write("HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nsec-websocket-accept: " +
                detail::webSocketAccept(key) + "\r\n\r\n");
        open = true;
      }
      while (take(c, in)) {
        if (c.closed) return;
      }
    }
  }

  /** One frame from the client, if it's here in full. */
  bool take(Client& c, std::string& in) {
    if (in.size() < 2) return false;
    const auto byte = [&](std::size_t i) { return static_cast<std::uint8_t>(in[i]); };
    std::uint64_t size = byte(1) & 0x7f;
    std::size_t head = 2;
    if (size >= 126) {
      const std::size_t bytes = size == 126 ? 2 : 8;
      head += bytes;
      if (in.size() < head) return false;
      size = 0;
      for (std::size_t i = 0; i < bytes; ++i) size = size << 8 | byte(2 + i);
    }
    if (in.size() < head + 4 + size) return false;
    const bool masked = byte(1) & 0x80;
    std::string payload = in.substr(head + 4, static_cast<std::size_t>(size));
    for (std::size_t i = 0; i < payload.size(); ++i) payload[i] = static_cast<char>(payload[i] ^ in[head + i % 4]);
    const int opcode = byte(0) & 0x0f;
    in.erase(0, head + 4 + static_cast<std::size_t>(size));
    if (!masked) std::abort();  // a client must
    if (opcode == 0x8) {
      c.closed = true;
      return true;
    }
    if (opcode == 0xA) {
      ++c.pongs;
      return true;
    }
    const Json frame = Json::parse(payload);
    {
      std::lock_guard<std::mutex> lock(c.mu_);
      c.received_.push_back(frame);
    }
    if (frame["t"] == "hello") {
      Answer answer;
      {
        std::lock_guard<std::mutex> lock(mu_);
        answer = answer_;
      }
      for (auto& f : answer(c)) c.push(f);
    }
    return true;
  }

  int listener_ = -1;
  std::atomic<bool> stop_{false};
  std::thread accepting_;
  mutable std::mutex mu_;
  std::vector<std::thread> serving_;
  std::vector<std::shared_ptr<Client>> clients_;
  Answer answer_ = [](Client& c) { return std::vector<Json>{ready(c)}; };
  std::string handshake_;
};

}  // namespace droidhub::testing
