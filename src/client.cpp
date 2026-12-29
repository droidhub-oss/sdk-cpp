#include <regex>

#include "connect.h"
#include "droidhub/droidhub.h"
#include "http.h"

namespace droidhub {

namespace {

std::string trimKey(std::string s) {
  // A key pasted from the console often brings a space or a newline with it.
  s.erase(0, s.find_first_not_of(" \t\r\n"));
  s.erase(s.find_last_not_of(" \t\r\n") + 1);
  return s;
}

Grant grantFrom(const Json& doc) {
  if (!doc.is_object()) throw Error("http_error", "The API's connect answer wasn't a grant.");
  auto str = [](const Json& obj, const char* name) {
    return obj.is_object() && obj.contains(name) && obj[name].is_string() ? obj[name].get<std::string>()
                                                                           : std::string();
  };
  Grant g;
  const Json transport = doc.value("transport", Json::object());
  g.transportKind = str(transport, "kind");
  g.transportUrl = str(transport, "url");
  g.transportToken = str(transport, "token");
  g.roomId = str(doc.value("room", Json::object()), "id");
  g.identity = str(doc, "identity");
  if (doc.contains("can") && doc["can"].is_array())
    for (auto& c : doc["can"])
      if (c.is_string()) g.can.push_back(c.get<std::string>());
  if (doc.contains("video") && doc["video"].is_string()) g.video = doc["video"].get<std::string>();
  g.expiresAt = str(doc, "expiresAt");
  g.media = doc.contains("media") ? doc["media"] : Json(nullptr);
  g.raw = doc;
  return g;
}

}  // namespace

void shutdown() { detail::shutdownLiveKit(); }

DroidHub::DroidHub(const std::string& key, ClientOptions options) {
  std::string k = trimKey(key);
  if (k.empty())
    throw Error("invalid_key",
                "No key given. Pass an API key (dh_api_…) or a stream key (dh_sk_…); check the environment variable "
                "it comes from.");
  if (k.rfind("dh_api_", 0) != 0 && k.rfind("dh_sk_", 0) != 0)
    throw Error("invalid_key", "That isn't a DroidHub key. Pass an API key (dh_api_…) or a stream key (dh_sk_…).");
  if (!(options.timeoutSeconds >= 0))
    throw Error("invalid_request", "timeoutSeconds must be a number of seconds, 0 or more (0: no limit).");
  std::string base = options.baseUrl.empty() ? DefaultBaseUrl : options.baseUrl;
  while (!base.empty() && base.back() == '/') base.pop_back();
  http_ = std::make_shared<detail::Http>(k, base, std::max(0, options.maxRetries), options.timeoutSeconds);
}

Json DroidHub::createRoom(const std::string& name, const Json& extra) const {
  Json body = extra.is_object() ? extra : Json::object();
  body["name"] = name;
  return http_->request("POST", "/rooms", body).at("room");
}

std::vector<Json> DroidHub::listRooms() const {
  Json rooms = http_->request("GET", "/rooms").at("rooms");
  return std::vector<Json>(rooms.begin(), rooms.end());
}

WhoAmI DroidHub::whoami() const { return http_->request("GET", "/key"); }

std::unique_ptr<Connection> DroidHub::connect(const ConnectOptions& options) const {
  if (http_->key().rfind("dh_sk_", 0) != 0)
    throw Error("invalid_request", "An API key reaches many rooms: name one with dh.room(id).connect().");
  WhoAmI me = whoami();
  if (!me.contains("roomId") || !me["roomId"].is_string())
    throw Error("http_error", "The API didn't say which room this stream key is for.");
  return room(me["roomId"].get<std::string>()).connect(options);
}

std::string Room::path() const { return "/rooms/" + detail::seg(id_); }

Json Room::get() const { return http_->request("GET", path()).at("room"); }

Grant Room::grant(const ConnectOptions& options) const {
  Json body = Json::object();
  if (options.identity) body["identity"] = *options.identity;
  if (options.can) body["can"] = *options.can;
  if (options.video) body["video"] = *options.video;
  if (options.name) body["name"] = *options.name;
  return grantFrom(http_->request("POST", path() + "/connect", body));
}

std::unique_ptr<Connection> Room::connect(const ConnectOptions& options) const {
  Grant granted = grant(options);
  if (granted.transportKind != "livekit")
    throw Error("unsupported_transport", "This version of the DroidHub C++ SDK can't connect over \"" +
                                             granted.transportKind + "\". Update it.");
  return detail::connectLiveKit(granted);
}

Estop Room::estop(const std::optional<std::string>& reason) const {
  std::optional<Json> body;
  if (reason) body = Json{{"reason", *reason}};
  Json state = http_->request("POST", path() + "/estop", body).at("estop");
  Estop e{state.value("at", std::string()), std::nullopt};
  if (state.contains("reason") && state["reason"].is_string()) e.reason = state["reason"].get<std::string>();
  return e;
}

void Room::clearEstop() const { http_->request("DELETE", path() + "/estop"); }

}  // namespace droidhub
