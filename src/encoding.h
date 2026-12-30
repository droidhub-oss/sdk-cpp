#pragma once

// Base64, and the SHA-1 a WebSocket handshake is checked with.

#include <array>
#include <cstdint>
#include <string>

namespace droidhub::detail {

std::string base64(const void* data, std::size_t size);
inline std::string base64(const std::string& data) { return base64(data.data(), data.size()); }
/** Throws std::invalid_argument for text that isn't base64. */
std::string fromBase64(const std::string& text);

/** Only for Sec-WebSocket-Accept (RFC 6455, 4.2.2): SHA-1 protects nothing here. */
std::array<std::uint8_t, 20> sha1(const std::string& data);
/** What a server answers this Sec-WebSocket-Key with. */
std::string webSocketAccept(const std::string& key);

}  // namespace droidhub::detail
