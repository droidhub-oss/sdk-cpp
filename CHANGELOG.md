# Changelog

Every version of the library, newest first.

## [Unreleased]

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

[0.1.0]: https://github.com/droidhub-oss/sdk-cpp/releases/tag/v0.1.0
