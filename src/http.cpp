#include "http.h"

#include <curl/curl.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <limits>
#include <mutex>
#include <random>
#include <thread>

#include "droidhub/droidhub.h"

namespace droidhub::detail {

namespace {

struct Response {
  std::string body;
  std::optional<double> retryAfter;
  std::optional<std::string> requestId;
};

size_t onBody(char* data, size_t size, size_t count, void* user) {
  static_cast<Response*>(user)->body.append(data, size * count);
  return size * count;
}

std::string trim(std::string s) {
  s.erase(0, s.find_first_not_of(" \t\r\n"));
  s.erase(s.find_last_not_of(" \t\r\n") + 1);
  return s;
}

size_t onHeader(char* data, size_t size, size_t count, void* user) {
  auto* res = static_cast<Response*>(user);
  std::string line(data, size * count);
  auto colon = line.find(':');
  if (colon != std::string::npos) {
    std::string name = line.substr(0, colon);
    std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return std::tolower(c); });
    std::string value = trim(line.substr(colon + 1));
    if (name == "retry-after") {
      try {
        double seconds = std::stod(value);
        if (seconds > 0 && std::isfinite(seconds)) res->retryAfter = seconds;
      } catch (...) {
      }
    } else if (name == "x-request-id" && !value.empty()) {
      res->requestId = value;
    }
  }
  return size * count;
}

bool retryable(const std::string& method, const Error& error) {
  // A 429 was refused before anything happened, so any request may repeat it. A network
  // error or a 502, 503 or 504 may have landed or not, so only reads repeat those.
  if (error.status() == 429) return true;
  if (method != "GET") return false;
  return error.status() == 0 || error.status() == 502 || error.status() == 503 || error.status() == 504;
}

double delayFor(int attempt, const Error& error) {
  if (error.retryAfter()) return *error.retryAfter();
  static thread_local std::mt19937 rng{std::random_device{}()};
  std::uniform_real_distribution<double> jitter(0.5, 1.0);
  return std::min(0.25 * std::pow(2.0, attempt), 4.0) * jitter(rng);
}

}  // namespace

void startCurl() {
  static std::once_flag once;
  std::call_once(once, [] { curl_global_init(CURL_GLOBAL_DEFAULT); });
}

std::string seg(const std::string& value) {
  static const char* hex = "0123456789ABCDEF";
  std::string out;
  for (unsigned char c : value) {
    if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '!' || c == '~' || c == '*' || c == '\'' ||
        c == '(' || c == ')') {
      out += static_cast<char>(c);
    } else {
      out += '%';
      out += hex[c >> 4];
      out += hex[c & 15];
    }
  }
  return out;
}

Http::Http(std::string key, std::string baseUrl, int maxRetries, double timeoutSeconds)
    : key_(std::move(key)), baseUrl_(std::move(baseUrl)), maxRetries_(maxRetries), timeoutSeconds_(timeoutSeconds) {
  startCurl();
}

Json Http::request(const std::string& method, const std::string& path, const std::optional<Json>& body) {
  for (int attempt = 0;; ++attempt) {
    try {
      return this->attempt(method, path, body);
    } catch (const Error& err) {
      if (attempt >= maxRetries_ || !retryable(method, err)) throw;
      double wait = delayFor(attempt, err);
      if (wait > MaxRetryWaitSeconds) throw;
      std::this_thread::sleep_for(std::chrono::microseconds(static_cast<long long>(wait * 1e6)));
    }
  }
}

Json Http::attempt(const std::string& method, const std::string& path, const std::optional<Json>& body) {
  CURL* curl = curl_easy_init();
  if (!curl) throw Error("network_error", method + " " + path + " failed: couldn't start an HTTP request.");
  std::unique_ptr<CURL, void (*)(CURL*)> guard(curl, curl_easy_cleanup);

  const std::string url = baseUrl_ + "/api/v2" + path;
  const std::string auth = "Authorization: Bearer " + key_;
  curl_slist* headers = curl_slist_append(nullptr, auth.c_str());
  headers = curl_slist_append(headers, "Accept: application/json");
  // VER-2: the API sees which SDK and version called.
  const std::string sdk = std::string("DroidHub-SDK: ") + SdkHeader;
  headers = curl_slist_append(headers, sdk.c_str());
  std::string payload;
  if (body) {
    payload = body->dump();
    headers = curl_slist_append(headers, "Content-Type: application/json");
  } else {
    // libcurl adds a form Content-Type to a POST; a request without a body sends none (AUTH-2).
    headers = curl_slist_append(headers, "Content-Type:");
  }
  std::unique_ptr<curl_slist, void (*)(curl_slist*)> headerGuard(headers, curl_slist_free_all);

  Response res;
  curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
  curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, method.c_str());
  curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
  curl_easy_setopt(curl, CURLOPT_USERAGENT, "droidhub-cpp/" DROIDHUB_VERSION);
  curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, onBody);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, &res);
  curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, onHeader);
  curl_easy_setopt(curl, CURLOPT_HEADERDATA, &res);
  // ERR-6: one limit for the whole attempt, answer included. A request that
  // took too long may have landed or not: it fails like no answer at all
  // (network_error, status 0), and only reads repeat it.
  // Past what a long holds (24.8 days with a 32-bit long) is no limit in practice.
  if (timeoutSeconds_ > 0 && timeoutSeconds_ * 1000 < static_cast<double>(std::numeric_limits<long>::max()))
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, std::max(1L, static_cast<long>(timeoutSeconds_ * 1000)));
  if (body) {
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, payload.c_str());
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(payload.size()));
  } else if (method == "POST" || method == "PUT" || method == "PATCH") {
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, "");
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, 0L);
  }

  CURLcode code = curl_easy_perform(curl);
  if (code == CURLE_OPERATION_TIMEDOUT) {
    char limit[32];
    std::snprintf(limit, sizeof limit, "%g", timeoutSeconds_);
    throw Error("network_error", method + " " + path + " got no answer within " + limit + " s.");
  }
  if (code != CURLE_OK) throw Error("network_error", method + " " + path + " failed: " + curl_easy_strerror(code));
  long status = 0;
  curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);

  Json data = res.body.empty() ? Json(nullptr) : Json::parse(res.body, nullptr, false);
  if (data.is_discarded()) data = nullptr;  // not JSON
  if (status >= 200 && status < 300) return data;

  Json error = data.is_object() && data.contains("error") && data["error"].is_object() ? data["error"] : Json::object();
  auto text = [&](const char* name) {
    return error.contains(name) && error[name].is_string() ? error[name].get<std::string>() : std::string();
  };
  std::string errCode = text("code");
  std::string message = text("message");
  std::string requestId = text("requestId");
  std::optional<std::string> id = requestId.empty() ? res.requestId : std::optional<std::string>(requestId);
  throw Error(errCode.empty() ? "http_error" : errCode,
              message.empty() ? method + " " + path + " answered " + std::to_string(status) : message,
              static_cast<int>(status), res.retryAfter, id);
}

}  // namespace droidhub::detail
