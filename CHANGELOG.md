# Changelog

Every version of the library, newest first.

## [Unreleased]

## [0.1.1] - 2026-12-29

Fixes. Code written for 0.1.0 builds and runs unchanged.

- `video.publishEncoded()` sends its frames. In 0.1.0 they were accepted and never left the device. Frames pushed together go out about 6 ms apart, because the media engine drops ones that come too close; that allows about 150 frames a second. An overloaded machine can still drop one, and `feedback()` then asks for a keyframe.
- Sound and video can be published at the same moment from two threads. The video could settle on the wrong codec, and encoded video then sent nothing.
- `disconnect()` stops failsafes and runs `onDisconnected` at once. They used to wait for the media engine to finish leaving, which can take seconds on a Mac.
- `audio.publish()`: frames of 20 ms or more, pushed faster than they play, wait for room as 10 ms ones do. They used to fail with `invalid_request` once a second of sound was queued.
- Publishing works with a server that doesn't send media settings. It used to throw an exception that isn't a `droidhub::Error`.
- On a Mac, a connection the server closes no longer ends the process with `SIGPIPE`: the library ignores that signal, unless the app handles it.
- Builds with CMake 3.20 to 3.23, as documented; Ubuntu 22.04's own CMake is enough. 0.1.0 needed 3.24.
- Linking `DroidHub::droidhub` turns on C++17 for your target.
- `publish_failed` and `send_failed` are in the list of error codes. The SDK already used them.
- README and examples: an encoded-video example, what to capture in handlers, when to call `shutdown()`, and how a handler that blocks delays a failsafe.
- A media test sends encoded video and sound through a real media server and counts the frames at each step, in CI too.

## [0.1.0] - 2026-12-29

First version: the C++ twin of `@droidhub/sdk` 0.9.0 and the Python SDK.

- Join a room with a stream key (`dh.connect()`) or an API key and an identity.
- Data on topics, reliable or lossy, to everyone or to some; `dh.` topics reserved.
- RPC both ways, with timeouts and the handler's own error codes.
- Video: raw frames (RGBA, BGRA, RGB24, I420, NV12) or your encoder's H.264 as is; receive others' video as frames.
- Audio: publish and receive 16-bit PCM.
- The room's e-stop, capabilities that follow the server, participants, the link's state.
- A failsafe that stops on silence, the sender leaving, the e-stop or the link.
- Rooms, grants, whoami and the e-stop over the REST API, with the platform's retry rules and a 60-second timeout (`ClientOptions::timeoutSeconds`).
- Every API request names the SDK: `DroidHub-SDK: cpp/<version>`.
- A room whose safety state this version can't read counts as e-stopped.
- Passes the SDK conformance suite (phase 1) and an end-to-end test against a real server.

[0.1.1]: https://github.com/droidhub-oss/sdk-cpp/releases/tag/v0.1.1
[0.1.0]: https://github.com/droidhub-oss/sdk-cpp/releases/tag/v0.1.0
