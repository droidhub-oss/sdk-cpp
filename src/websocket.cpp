#include "websocket.h"

#include <curl/curl.h>

#ifndef _WIN32
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#endif

#include <algorithm>
#include <array>
#include <cctype>

#include "droidhub/droidhub.h"
#include "encoding.h"
#include "http.h"

namespace droidhub::detail {

namespace {

/** At most this much is handed to the system at a time, and it holds about as much unsent. */
constexpr std::size_t PieceBytes = 16 * 1024;
/** The largest message taken in: a room's whole roster fits many times over. */
constexpr std::size_t MaxMessageBytes = 16 * 1024 * 1024;
constexpr std::size_t MaxHeadBytes = 64 * 1024;

struct Address {
  /** What libcurl connects to: http:// or https://. */
  std::string url;
  std::string host;
  std::string target;
};

Address addressOf(const std::string& url) {
  Address a;
  std::string rest;
  if (url.rfind("ws://", 0) == 0) {
    rest = url.substr(5);
    a.url = "http://";
  } else if (url.rfind("wss://", 0) == 0) {
    rest = url.substr(6);
    a.url = "https://";
  } else {
    throw BadAddress("\"" + url + "\" isn't a WebSocket address");
  }
  rest = rest.substr(0, rest.find('#'));
  const auto end = rest.find_first_of("/?");
  a.host = rest.substr(0, end);
  if (auto at = a.host.rfind('@'); at != std::string::npos) a.host.erase(0, at + 1);
  a.target = end == std::string::npos ? "/" : rest.substr(end);
  if (a.target[0] == '?') a.target.insert(0, "/");
  const bool plain = std::all_of(rest.begin(), rest.end(), [](unsigned char c) { return c > ' ' && c != 0x7f; });
  if (a.host.empty() || !plain) throw BadAddress("\"" + url + "\" isn't a WebSocket address");
  a.url += a.host;
  return a;
}

std::string lower(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return s;
}

int stopWhenAsked(void* stopped, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
  return (*static_cast<std::function<bool()>*>(stopped))() ? 1 : 0;
}

/**
 * Have the system hold only a little of what the network hasn't taken. It
 * would otherwise buffer seconds of commands before the SDK could tell that
 * the link is behind.
 */
void keepLittleUnsent(curl_socket_t socket) {
#if !defined(_WIN32) && defined(TCP_NOTSENT_LOWAT)
  int bytes = static_cast<int>(PieceBytes);
  setsockopt(socket, IPPROTO_TCP, TCP_NOTSENT_LOWAT, &bytes, sizeof bytes);
#else
  (void)socket;
#endif
}

curl_socket_t socketOf(CURL* curl) {
  curl_socket_t socket = CURL_SOCKET_BAD;
  if (curl_easy_getinfo(curl, CURLINFO_ACTIVESOCKET, &socket) != CURLE_OK || socket == CURL_SOCKET_BAD)
    throw WebSocketError("the connection was lost");
  return socket;
}

}  // namespace

Waiter::Waiter() {
  startCurl();
  multi_ = curl_multi_init();
  if (!multi_) throw std::bad_alloc();
}
Waiter::~Waiter() { curl_multi_cleanup(multi_); }
void Waiter::wake() { curl_multi_wakeup(multi_); }

WebSocket::WebSocket(const std::string& url, Waiter& waiter, std::chrono::milliseconds timeout,
                     std::function<bool()> stopped)
    : waiter_(waiter), heard_(Clock::now()) {
  try {
    open(url, timeout, std::move(stopped));
  } catch (...) {
    if (curl_) curl_easy_cleanup(curl_);
    throw;
  }
}

WebSocket::~WebSocket() { curl_easy_cleanup(curl_); }

void WebSocket::open(const std::string& url, std::chrono::milliseconds timeout, std::function<bool()> stopped) {
  const auto deadline = Clock::now() + timeout;
  const Address address = addressOf(url);
  curl_ = curl_easy_init();
  if (!curl_) throw WebSocketError("couldn't start a connection");
  std::array<char, CURL_ERROR_SIZE> detail{};
  curl_easy_setopt(curl_, CURLOPT_ERRORBUFFER, detail.data());
  if (curl_easy_setopt(curl_, CURLOPT_URL, address.url.c_str()) != CURLE_OK)
    throw BadAddress("\"" + url + "\" isn't a WebSocket address");
  curl_easy_setopt(curl_, CURLOPT_CONNECT_ONLY, 1L);
  curl_easy_setopt(curl_, CURLOPT_HTTP_VERSION, static_cast<long>(CURL_HTTP_VERSION_1_1));  // HTTP/2 can't upgrade
  curl_easy_setopt(curl_, CURLOPT_HTTPPROXYTUNNEL, 1L);  // through a proxy, if the system has one
  curl_easy_setopt(curl_, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(curl_, CURLOPT_TCP_KEEPALIVE, 1L);
  curl_easy_setopt(curl_, CURLOPT_TIMEOUT_MS, std::max(1L, static_cast<long>(timeout.count())));
  curl_easy_setopt(curl_, CURLOPT_NOPROGRESS, 0L);
  curl_easy_setopt(curl_, CURLOPT_XFERINFOFUNCTION, stopWhenAsked);
  curl_easy_setopt(curl_, CURLOPT_XFERINFODATA, &stopped);
  const CURLcode code = curl_easy_perform(curl_);
  curl_easy_setopt(curl_, CURLOPT_ERRORBUFFER, nullptr);
  curl_easy_setopt(curl_, CURLOPT_NOPROGRESS, 1L);
  if (code == CURLE_URL_MALFORMAT) throw BadAddress("\"" + url + "\" isn't a WebSocket address");
  if (code != CURLE_OK) throw WebSocketError(detail[0] ? detail.data() : curl_easy_strerror(code));
  keepLittleUnsent(socketOf(curl_));
  handshake(address.host, address.target, deadline, stopped);
}

void WebSocket::handshake(const std::string& host, const std::string& target, Clock::time_point deadline,
                          const std::function<bool()>& stopped) {
  std::array<std::uint32_t, 4> nonce{};
  for (auto& word : nonce) word = random_();
  const std::string key = base64(nonce.data(), sizeof nonce);
  next_ = "GET " + target + " HTTP/1.1\r\nHost: " + host +
          "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Key: " + key +
          "\r\nUser-Agent: droidhub-cpp/" DROIDHUB_VERSION "\r\n\r\n";
  std::size_t end;
  while ((end = in_.find("\r\n\r\n")) == std::string::npos) {
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now());
    if (left.count() <= 0) throw WebSocketError("the server didn't answer");
    if (in_.size() > MaxHeadBytes) throw WebSocketError("the server's answer makes no sense");
    if (stopped()) throw WebSocketError("stopped");
    wait(left);
  }
  const std::string head = in_.substr(0, end + 2);
  taken_ = end + 4;

  const std::string status = head.substr(0, head.find("\r\n"));
  if (status.rfind("HTTP/1.1 101", 0) != 0) throw WebSocketError("the server answered \"" + status + "\"");
  std::string accept;
  for (std::size_t at = status.size() + 2; at < head.size();) {
    const auto next = head.find("\r\n", at);
    const std::string line = head.substr(at, next - at);
    const auto colon = line.find(':');
    if (colon != std::string::npos && lower(line.substr(0, colon)) == "sec-websocket-accept") {
      accept = line.substr(colon + 1);
      accept.erase(0, accept.find_first_not_of(" \t"));
      accept.erase(accept.find_last_not_of(" \t") + 1);
    }
    at = next + 2;
  }
  if (accept != webSocketAccept(key)) throw WebSocketError("the server isn't a WebSocket server");
}

void WebSocket::frame(std::uint8_t opcode, const std::string& payload) {
  const std::size_t size = payload.size();
  next_ += static_cast<char>(0x80 | opcode);
  if (size < 126) {
    next_ += static_cast<char>(0x80 | size);
  } else {
    const int bytes = size <= 0xffff ? 2 : 8;
    next_ += static_cast<char>(0x80 | (bytes == 2 ? 126 : 127));
    for (int shift = (bytes - 1) * 8; shift >= 0; shift -= 8)
      next_ += static_cast<char>(static_cast<std::uint64_t>(size) >> shift & 0xff);
  }
  const std::uint32_t random = random_();
  std::array<char, 4> mask{};
  for (std::size_t i = 0; i < 4; ++i) mask[i] = static_cast<char>(random >> (8 * i) & 0xff);
  next_.append(mask.data(), mask.size());
  const std::size_t start = next_.size();
  next_ += payload;
  for (std::size_t i = 0; i < size; ++i) next_[start + i] = static_cast<char>(next_[start + i] ^ mask[i % 4]);
}

void WebSocket::wait(std::chrono::milliseconds timeout) {
  if (!lost_.empty()) throw WebSocketError(lost_);
  curl_waitfd fd{};
  fd.fd = socketOf(curl_);
  fd.events = static_cast<short>(CURL_WAIT_POLLIN | (unsent() > 0 ? CURL_WAIT_POLLOUT : 0));
  int ready = 0;
  const auto ms = std::clamp<long long>(timeout.count(), 0, 60000);
  if (curl_multi_poll(waiter_.multi_, &fd, 1, static_cast<int>(ms), &ready) != CURLM_OK)
    throw WebSocketError("couldn't wait for the connection");
  read();  // always: a connection that broke may only say so here
  // Only when there's room, so what the network hasn't taken stays in line here, where it can be counted.
  if (lost_.empty() && fd.revents & CURL_WAIT_POLLOUT) write();
}

void WebSocket::read() {
  if (taken_ > 0) {
    in_.erase(0, taken_);
    taken_ = 0;
  }
  std::array<char, PieceBytes> piece;
  // Enough for now once there's a lot: what's waiting to be sent has its turn too.
  while (in_.size() < MaxMessageBytes + PieceBytes) {
    std::size_t got = 0;
    const CURLcode code = curl_easy_recv(curl_, piece.data(), piece.size(), &got);
    if (code == CURLE_AGAIN) return;
    if (code != CURLE_OK) lost_ = std::string("the connection was lost: ") + curl_easy_strerror(code);
    else if (got == 0) lost_ = "the server closed the connection";
    if (!lost_.empty()) return;
    heard_ = Clock::now();
    in_.append(piece.data(), got);
  }
}

void WebSocket::write() {
  if (written_ == writing_.size()) {
    writing_.swap(next_);
    next_.clear();
    written_ = 0;
  }
  const std::size_t size = std::min(PieceBytes, writing_.size() - written_);
  if (size == 0) return;
  std::size_t sent = 0;
  const CURLcode code = curl_easy_send(curl_, writing_.data() + written_, size, &sent);
  if (code == CURLE_AGAIN) return;
  if (code != CURLE_OK) lost_ = std::string("the connection was lost: ") + curl_easy_strerror(code);
  else written_ += sent;
}

bool WebSocket::receive(std::string& message) {
  for (;;) {
    const std::size_t have = in_.size() - taken_;
    if (have < 2) return false;
    const auto byte = [&](std::size_t i) { return static_cast<std::uint8_t>(in_[taken_ + i]); };
    const bool last = byte(0) & 0x80;
    const int opcode = byte(0) & 0x0f;
    if (byte(0) & 0x70 || byte(1) & 0x80) throw WebSocketError("the server sent a frame that makes no sense");
    std::uint64_t size = byte(1);
    std::size_t head = 2;
    if (size >= 126) {
      const std::size_t bytes = size == 126 ? 2 : 8;
      head += bytes;
      if (have < head) return false;
      size = 0;
      for (std::size_t i = 0; i < bytes; ++i) size = size << 8 | byte(2 + i);
    }
    if (size > MaxMessageBytes || parts_.size() + size > MaxMessageBytes)
      throw WebSocketError("the server sent a message that's too large");
    if (have < head + size) return false;
    std::string payload = in_.substr(taken_ + head, static_cast<std::size_t>(size));
    taken_ += head + static_cast<std::size_t>(size);

    switch (opcode) {
      case 0x0:
      case 0x1:
      case 0x2:
        if ((opcode == 0x0) != partial_) throw WebSocketError("the server sent a frame that makes no sense");
        parts_ += payload;
        partial_ = !last;
        if (!last) continue;
        message = std::move(parts_);
        parts_.clear();
        return true;
      case 0x8:
        throw WebSocketError("the server closed the connection");
      case 0x9:
        frame(0xA, payload);
        continue;
      case 0xA:
        continue;
      default:
        throw WebSocketError("the server sent a frame that makes no sense");
    }
  }
}

}  // namespace droidhub::detail
