#pragma once

#include <optional>
#include <stdexcept>
#include <string>

namespace droidhub {

/**
 * Every failure the SDK reports: an API error, a refused action, a network
 * problem. `code()` is the machine-readable reason; compare it with the codes
 * you handle and treat the rest as a failure (the API may add codes).
 *
 * The API (status is its HTTP status): unauthorized 401, insufficient_scope 403,
 * insufficient_capability 403, wrong_room 403, identity_fixed 403,
 * identity_not_allowed 403, invalid_request 400, not_found 404, payload_too_large
 * 413, rate_limited 429, room_paused 409, room_full 409, too_many_connections 409,
 * usage_limit_reached 402, spend_cap_reached 402, sdk_outdated 426, unavailable
 * 503, pause_unconfirmed 503 (the pause may not be in force yet: ask again),
 * internal_error 500 (quote requestId() when you report it), and more.
 *
 * The SDK (status 0 unless noted): invalid_key, network_error, http_error,
 * unsupported_transport, connect_failed, not_connected, room_paused 409,
 * insufficient_capability 403, payload_too_large 413, media_fixed 409,
 * publish_failed, rpc_timeout, rpc_unknown_method, rpc_error.
 */
class Error : public std::runtime_error {
 public:
  Error(std::string code, const std::string& message, int status = 0,
        std::optional<double> retryAfter = std::nullopt, std::optional<std::string> requestId = std::nullopt)
      : std::runtime_error(message),
        code_(std::move(code)),
        status_(status),
        retryAfter_(retryAfter),
        requestId_(std::move(requestId)) {}

  /** Machine-readable reason, such as not_found, insufficient_scope or rate_limited. */
  const std::string& code() const noexcept { return code_; }
  /** What went wrong, for people. Same as what(). */
  std::string message() const { return what(); }
  /** HTTP status for API errors; 0 when the request never got an answer. */
  int status() const noexcept { return status_; }
  /** Seconds to wait before trying again, when the API said so. */
  std::optional<double> retryAfter() const noexcept { return retryAfter_; }
  /** The API's id for the request (req_…). Find it in the console's Logs. */
  const std::optional<std::string>& requestId() const noexcept { return requestId_; }

 private:
  std::string code_;
  int status_;
  std::optional<double> retryAfter_;
  std::optional<std::string> requestId_;
};

}  // namespace droidhub
