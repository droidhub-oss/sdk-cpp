#include "droidhub/error.h"
#include "droidhub/types.h"

namespace droidhub {

Json Message::json() const {
  Json doc = Json::parse(bytes.begin(), bytes.end(), nullptr, false);
  if (doc.is_discarded()) throw Error("invalid_request", "The message on " + topic + " isn't JSON.");
  return doc;
}

const char* toString(ConnectionState state) {
  switch (state) {
    case ConnectionState::Connected:
      return "connected";
    case ConnectionState::Reconnecting:
      return "reconnecting";
    case ConnectionState::Disconnected:
      return "disconnected";
  }
  return "unknown";
}

const char* toString(FailsafeState state) {
  switch (state) {
    case FailsafeState::Idle:
      return "idle";
    case FailsafeState::Active:
      return "active";
    case FailsafeState::Stopped:
      return "stopped";
  }
  return "unknown";
}

const char* toString(FailsafeReason reason) {
  switch (reason) {
    case FailsafeReason::Timeout:
      return "timeout";
    case FailsafeReason::SenderLeft:
      return "sender_left";
    case FailsafeReason::Estop:
      return "estop";
    case FailsafeReason::Reconnecting:
      return "reconnecting";
    case FailsafeReason::Disconnected:
      return "disconnected";
  }
  return "unknown";
}

}  // namespace droidhub
