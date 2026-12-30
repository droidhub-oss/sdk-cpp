#pragma once

#include <optional>
#include <string>

#include "droidhub/droidhub.h"
#include "droidhub/error.h"
#include "droidhub/types.h"

namespace droidhub::detail {

/** Get libcurl ready, once per process. */
void startCurl();

/** The longest Retry-After the SDK waits out by itself; longer ones are thrown. */
inline constexpr double MaxRetryWaitSeconds = 30;

/** What every API request sends as DroidHub-SDK (VER-2). */
inline constexpr char SdkHeader[] = "cpp/" DROIDHUB_VERSION;

/** One client's way to the v2 API: its key, base URL and retry budget. */
class Http {
 public:
  Http(std::string key, std::string baseUrl, int maxRetries, double timeoutSeconds);

  /**
   * One call to the v2 API: JSON in, JSON out, errors as droidhub::Error.
   * Retries what's safe to retry up to maxRetries times: any request the API
   * rate-limited (429), and reads that got no answer or a 502, 503 or 504.
   */
  Json request(const std::string& method, const std::string& path, const std::optional<Json>& body = std::nullopt);

  const std::string& key() const { return key_; }

 private:
  Json attempt(const std::string& method, const std::string& path, const std::optional<Json>& body);

  std::string key_;
  std::string baseUrl_;
  int maxRetries_;
  double timeoutSeconds_;
};

/** A path segment, escaped the way encodeURIComponent escapes it. */
std::string seg(const std::string& value);

}  // namespace droidhub::detail
