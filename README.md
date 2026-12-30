# DroidHub for C++

Connect a Linux robot, or any C++ app, to a DroidHub room. Send its cameras
and microphone, take its commands, answer calls, and stop safely when the link
drops. What the video and the data mean is up to your app.

This is the C++ twin of [`@droidhub/sdk`](https://github.com/droidhub-oss/sdk-js)
and the [Python SDK](https://github.com/droidhub-oss/sdk-python): the same
rooms, data, RPC, pause and failsafe, call for call, in C++17. Messages travel
over a WebSocket, video and audio over WebRTC through
[LiveKit's C++ SDK](https://github.com/livekit/client-sdk-cpp); nothing about
either leaks into your code.

Runs on Linux (x64 and arm64: Ubuntu 22.04 and later, Debian 12, Raspberry Pi
OS 64-bit, Jetson) and macOS. It passes the
[DroidHub SDK conformance suite](https://github.com/droidhub-oss/sdk-conformance).

## Install

CMake 3.20 or later, a C++17 compiler, Git and libcurl (`sudo apt install
cmake g++ git libcurl4-openssl-dev`). The build downloads LiveKit's prebuilt C++
SDK for your platform, nlohmann/json and (for the tests) doctest.

```cmake
cmake_minimum_required(VERSION 3.20)
project(my_robot CXX)
set(CMAKE_CXX_STANDARD 17)

include(FetchContent)
FetchContent_Declare(droidhub GIT_REPOSITORY https://github.com/droidhub-oss/sdk-cpp.git GIT_TAG v0.2.0)
FetchContent_MakeAvailable(droidhub)

add_executable(my_robot main.cpp)
target_link_libraries(my_robot PRIVATE DroidHub::droidhub)
```

Or build and install it, then `find_package(DroidHub)`:

```sh
cmake -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j
sudo cmake --install build
```

Already have LiveKit's C++ SDK? Put it on `CMAKE_PREFIX_PATH`, or turn
`DROIDHUB_FETCH_LIVEKIT` off and point `LiveKit_DIR` at it.

## A robot in one file

Your server mints a stream key for the robot (`dh.room(id).keys.create(...)`
in the JavaScript or Python SDK, or the console). The robot needs only that key:

```cpp
#include <droidhub/droidhub.h>

#include <cstdlib>

void run() {
  droidhub::DroidHub dh(std::getenv("DROIDHUB_KEY"));  // dh_sk_…
  auto conn = dh.connect();                              // a stream key knows its room

  // Stop the motors when commands stop: 500 ms of silence, the pilot leaving,
  // the room being paused, or the link dropping.
  droidhub::FailsafeOptions safety;
  safety.topics = std::vector<std::string>{"drive"};
  auto failsafe = conn->failsafe(safety);
  failsafe.onStop([](droidhub::FailsafeReason) { setMotors(0, 0); });

  conn->data.on("drive", [failsafe](const droidhub::Message& m) {
    if (!failsafe.active()) return;
    auto cmd = m.json();
    setMotors(cmd["l"], cmd["r"]);
  });

  conn->rpc.handle("battery", [](const droidhub::Json&, const droidhub::RpcContext&) {
    return droidhub::Json{{"volts", readBattery()}};
  });

  auto camera = conn->video.publish({1280, 720});
  while (conn->state() != droidhub::ConnectionState::Disconnected) {
    camera->pushFrame(captureFrame());  // RGBA, BGRA, RGB24, I420 or NV12
  }
}  // leaves the room

int main() {
  run();
  droidhub::shutdown();  // at the very end, with no connection left
}
```

[`examples/rover.cpp`](examples/rover.cpp) and
[`examples/camera.cpp`](examples/camera.cpp) are complete programs:

```sh
DROIDHUB_KEY=dh_sk_… ./build/rover
```

## Keys

- **Stream key** (`dh_sk_…`): bound to one room, often to one identity, with
  the capabilities it allows: `video.publish`, `video.receive`,
  `audio.publish`, `audio.receive`, `data.publish`. This is what goes on a
  robot. `dh.connect()` joins its room as its identity.
- **API key** (`dh_api_…`): acts for your organisation. Keep it on your
  server. With one, name the room and an identity:
  `dh.room(id).connect({.identity = "rover-1"})` (C++20) or set
  `ConnectOptions::identity`.

A key with spaces or a newline around it is trimmed. Anything that isn't a
DroidHub key fails at once with `invalid_key`.

## Connections

`connect()` blocks until joined and returns a `std::unique_ptr<Connection>`.
Handlers run on the connection's own event thread, one at a time, in the order
things happened; every method may be called from any thread. Video and audio
frames arrive on media threads instead.

Failsafe timers run on that event thread too, so a handler that blocks holds
them up: no failsafe can time out until it returns. Waiting on an RPC call's
future inside a handler works, but blocks for as long as the answer takes. On a
device that moves, wait for it on a thread of your own.

| | |
|---|---|
| `conn->data.send(topic, payload, {to, reliable})` | Send text or bytes, up to 15 KiB, to everyone, or to `to`. Every message arrives, in order, unless `reliable = false`: that's for a stream of positions, where only the newest matters once a link is slow. `sendJson()` for JSON. Needs `data.publish`; fails with `room_paused` while the room is paused and `not_connected` while the link is down. Topics starting with `dh.` are reserved. |
| `conn->data.on(topic, handler)` | Receive a topic, or every topic with `"*"`. `m.from` is unset for a message your server sent. |
| `conn->rpc.call(identity, method, payload, timeoutMs)` | Call a method on another connection. Returns a `std::future<Json>`; `get()` throws `rpc_timeout`, `rpc_unknown_method` or the handler's own code. |
| `conn->rpc.handle(method, handler)` | Answer a method. Return JSON; throw `droidhub::Error` to fail with its code. |
| `conn->video.publish({w, h}, options)` | Publish raw frames. Options override the room's settings: `resolution`, `framerate`, `maxBitrateKbps`, `codec`, `simulcast`, `priority`. |
| `conn->video.publishEncoded({Codec::H264, w, h})` | Publish your encoder's output as is (a Pi's or Jetson's hardware H.264). See below. |
| `conn->video.onStream(handler)` | Someone's video arrived; `video->onFrame(handler, PixelFormat::Rgba)` for its frames. Only the newest is kept when a handler is busy or several come at once. |
| `conn->audio.publish({48000, 1})` | Publish 16-bit PCM; `pushFrame()` 10 ms at a time, `mute()`, `unmute()`. About a second of sound can wait; past that, `pushFrame()` blocks until there's room. |
| `conn->audio.onStream(handler)` | Someone's sound arrived; `onFrame()` for its PCM. |
| `conn->failsafe({topics, timeoutMs})` | See below. |
| `conn->onPaused`, `onRefused`, `onCapabilities`, `onParticipantJoined`, `onParticipantLeft`, `onParticipantUpdated`, `onReconnecting`, `onReconnected`, `onDisconnected` | Events. Each returns a function that unsubscribes. `onRefused` is a message you sent that wasn't carried, and why. |
| `conn->can()`, `paused()`, `state()`, `participants()`, `media()` | What it may do, the room's pause, the link, who's there, the room's media settings. |
| `conn->disconnect()` | Leave. Destroying the connection leaves too. |

A connection that drops comes back by itself, as the same identity, for up to a
minute. Until then `state()` is `Reconnecting`, sending data fails with
`not_connected`, and `onReconnecting` and `onReconnected` say when. Messages
others sent meanwhile are lost.

A connection with only `data.publish` never starts WebRTC. To publish or
receive media, ask for it when you connect: `media_fixed` says it's too late.

Your server can pause a room with `dh.room(id).pause(reason)` and `resume()`.
Nobody can send data while it's paused; video and audio carry on.

When a connection ends, by `disconnect()` or by destroying it, its failsafes
stop with `disconnected` and `onDisconnected` runs before the destructor
returns. So, for what your handlers use:

- Declare it before the connection, or capture a copy. A `Failsafe` is a small
  handle: capture it by value.
- Don't reach the connection through its `unique_ptr`: with Clang's library (a
  Mac) that's already null while it's being destroyed. Capture a reference to
  the connection itself: `auto& c = *conn;`.
- A video or audio frame handler that's running when the connection ends may
  finish after it's gone. Give it a `std::shared_ptr` to what it uses.

Call `droidhub::shutdown()` once, at the end of your program, after every
connection is gone. The process can't connect again after it.

`onDisconnected` says why it ended: `superseded` (another connection took this
identity), `removed`, `room_closed`, `server_shutdown`, `network` or `client`.

### Video you've already compressed

`publishEncoded()` sends your encoder's frames without encoding them again: one
complete frame per `pushFrame()`, for H.264 in Annex B with start codes and no
B-frames. Follow what the network asks, or viewers see nothing: a picture starts
at a keyframe, and `feedback()` asks for one when someone joins and after a loss,
again before each frame until you send it.

```cpp
auto video = conn->video.publishEncoded({droidhub::Codec::H264, 1280, 720});
while (conn->state() != droidhub::ConnectionState::Disconnected) {
  auto asked = video->feedback();
  if (asked.keyframeRequested) encoder.requestKeyframe();
  if (asked.targetBitrateBps) encoder.setBitrate(*asked.targetBitrateBps);
  auto frame = encoder.next();
  video->pushFrame(frame.data, frame.keyframe);
}
```

Frames pushed together go out about 6 ms apart, because the media engine drops
ones that come too close: `pushFrame()` waits that long, and takes at most about
150 frames a second. On an overloaded machine a frame can still be dropped after
`pushFrame()` returned true. Viewers' picture then holds still, and `feedback()`
asks for a keyframe: send one and it carries on.

### On a Mac

- With a VPN or a network filter running, leaving a room can take several
  seconds: macOS is slow to close those sockets. `onDisconnected` and your
  failsafes don't wait for it.
- The first connection makes the process ignore `SIGPIPE`, unless you've set a
  handler for it. The media engine can raise it when a server closes a
  connection, and it would end your app without a message.

## Failsafe

A failsafe says when to stop moving. Data on its topics is input: the first
input makes it active, and it stops, once, for the first of:

- `timeout`: no input for `timeoutMs` (default 500; 0 turns the timer off)
- `sender_left`: whoever sent the latest input left the room
- `paused`: the room was paused
- `reconnecting`, `disconnected`: the link dropped or ended

It comes back only with new input, never by itself when the room resumes or the
link returns. Messages still reach your handlers while it's stopped: check
`failsafe.active()`.

## Errors

Every failure is a `droidhub::Error` with `code()`, `status()` (the HTTP
status, or 0), `retryAfter()` and `requestId()` (quote it when you report a
problem; the console's Logs find it). Rate-limited requests are retried after
their `Retry-After`, and reads that fail in transit are retried, up to
`ClientOptions::maxRetries` (default 2). A request with no answer after
`ClientOptions::timeoutSeconds` (default 60; 0 for no limit) fails with
`network_error`, and only reads are retried. Every request sends
`DroidHub-SDK: cpp/<version>`.

## Tests

```sh
cmake -B build && cmake --build build -j && ./build/droidhub_tests
```

The unit tests run everything but the media engine, against a stand-in for the
data service. The media test sends encoded video and sound through a real media
server and counts the frames at each step, from the camera to the viewer's
handler. It needs [`livekit-server`](https://github.com/livekit/livekit/releases)
and Python 3, and no DroidHub account:

```sh
python3 tests/media.py build/droidhub_media_test
```

The end-to-end test drives a C++ device from a Python pilot against a real server:

```sh
pip install "droidhub[rtc]"
DROIDHUB_API_KEY=dh_api_… DROIDHUB_BASE_URL=https://platform.droidhub.cloud \
  python tests/e2e.py build/droidhub_e2e_device
```

## Releases

Versions follow semver; [`CHANGELOG.md`](CHANGELOG.md) says what changed. To
release, set the version in `CMakeLists.txt` and `DROIDHUB_VERSION`, add its
changelog section, and push the tag `vX.Y.Z`.

## License

MIT
