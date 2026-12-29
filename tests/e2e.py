"""
End-to-end test of the C++ SDK against a real DroidHub server: the C++
device (droidhub_e2e_device) joins with a stream key; a Python pilot (the
droidhub Python SDK with its rtc extra) drives it and checks what it prints.

    DROIDHUB_API_KEY=dh_api_… DROIDHUB_BASE_URL=http://localhost:3100 \\
      python tests/e2e.py build/droidhub_e2e_device
"""

import asyncio
import os
import sys
import time

from droidhub import AudioFormat, AudioFrame, DroidHub, DroidHubError, FrameSource, VideoFrame

DEVICE = sys.argv[1]
BASE = os.environ.get("DROIDHUB_BASE_URL", "http://localhost:3100")
results = []


def check(ok, what, detail=""):
    results.append(ok)
    print(f"{'PASS' if ok else 'FAIL'} {what}{f'  ({detail})' if detail else ''}", flush=True)


class Device:
    """The C++ device as a process: its lines, and a way to wait for one."""

    def __init__(self, proc):
        self.proc = proc
        self.lines = []
        self.task = asyncio.ensure_future(self._read())

    async def _read(self):
        while True:
            raw = await self.proc.stdout.readline()
            if not raw:
                return
            line = raw.decode().rstrip()
            self.lines.append(line)
            print(f"    device: {line}", flush=True)

    async def wait(self, predicate, timeout=10.0, since=0):
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            for line in self.lines[since:]:
                if predicate(line):
                    return line
            await asyncio.sleep(0.02)
        return None

    def mark(self):
        return len(self.lines)


async def main():
    dh = DroidHub(key=os.environ["DROIDHUB_API_KEY"], base_url=BASE)
    room = await dh.room.create(name="cpp e2e")
    rid = room["id"]
    key = await dh.room(rid).keys.create(
        identity="rover", can=["video.publish", "video.receive", "audio.receive", "data.publish"], expires_in="1h"
    )

    pilot = await dh.room(rid).connect(identity="pilot", can=["video.receive", "video.publish", "audio.publish", "data.publish"])

    @pilot.rpc.handle("ack")
    def ack(payload, ctx):
        return payload

    telemetry = []
    pilot.data.on("telemetry", lambda m: telemetry.append(m))
    videos = []
    pilot.video.on("stream", lambda v: videos.append(v))

    env = dict(os.environ, DROIDHUB_KEY=key["streamKey"], DROIDHUB_BASE_URL=BASE)
    proc = await asyncio.create_subprocess_exec(DEVICE, env=env, stdout=asyncio.subprocess.PIPE)
    dev = Device(proc)
    try:
        joined = await dev.wait(lambda l: l.startswith("joined rover") or l.startswith("error"), 20)
        check(joined is not None and joined.startswith("joined rover"), "AUTH: the device joins with a stream key, as its identity", joined or "")
        check(joined is not None and "data.publish" in joined, "CAP-1: it starts with the grant's capabilities", joined or "")
        # Let the pilot see the device (and LiveKit learn who's who) before sending.
        end = time.monotonic() + 10
        while time.monotonic() < end and not any(p.identity == "rover" for p in pilot.participants()):
            await asyncio.sleep(0.1)
        await asyncio.sleep(2.5)

        # ---- data and the failsafe
        m = dev.mark()
        for _ in range(5):
            await pilot.data.send("drive", '{"l":1}')
            await asyncio.sleep(0.05)
        line = await dev.wait(lambda l: l.startswith("drive pilot"), since=m)
        check(line is not None and line.endswith("active=1"), "DATA-4/FS-3: input reaches the handler, from the pilot, with the failsafe active", line or "")
        line = await dev.wait(lambda l: l.startswith("stop "), since=m, timeout=3)
        check(line == "stop timeout", "FS-3: silence stops it with timeout", line or "")
        m = dev.mark()
        await pilot.data.send("drive", '{"l":1}')
        check(await dev.wait(lambda l: l == "resume", since=m) is not None, "FS-5: new input resumes it")
        await dev.wait(lambda l: l == "stop timeout", since=m, timeout=3)

        # ---- RPC both ways
        answer = await pilot.rpc.call("rover", "battery", None, timeout_ms=5000)
        check(answer == {"volts": 11.7}, "RPC-1: the pilot calls the device", str(answer))
        try:
            await pilot.rpc.call("rover", "fail", None, timeout_ms=5000)
            check(False, "RPC-2: the handler's own code passes through")
        except DroidHubError as e:
            check(e.code == "busy" and e.message == "Calibrating.", "RPC-2: the handler's own code passes through", e.code)
        try:
            await pilot.rpc.call("rover", "nope", None, timeout_ms=5000)
            check(False, "RPC-2: an unhandled method is rpc_unknown_method")
        except DroidHubError as e:
            check(e.code == "rpc_unknown_method", "RPC-2: an unhandled method is rpc_unknown_method", e.code)
        m = dev.mark()
        await pilot.data.send("cmd", "call")
        line = await dev.wait(lambda l: l.startswith("result"), since=m)
        check(line == "result ok seq=3", "RPC-1: the device calls the pilot and waits inside its handler", line or "")

        # ---- data from the device
        await pilot.data.send("cmd", "telemetry")
        end = time.monotonic() + 5
        while time.monotonic() < end and not telemetry:
            await asyncio.sleep(0.05)
        check(bool(telemetry) and telemetry[0].json() == {"volts": 11.7} and telemetry[0].from_ == "rover", "DATA-1: lossy telemetry from the device reaches the pilot")

        # ---- video both ways, audio to the device
        end = time.monotonic() + 10
        while time.monotonic() < end and not videos:
            await asyncio.sleep(0.1)
        check(bool(videos) and videos[0].from_ == "rover", "the pilot receives the device's video", str(videos[:1]))
        frames = 0
        size = None
        if videos:
            async def count():
                nonlocal frames, size
                async for f in videos[0].frames():
                    frames += 1
                    size = (f.width, f.height)
                    if frames >= 10:
                        return
            try:
                await asyncio.wait_for(count(), 15)
            except asyncio.TimeoutError:
                pass
        check(frames >= 10 and size == (320, 240), "its frames decode at the published size", f"{frames} frames, {size}")

        cam = await pilot.video.publish(FrameSource(160, 120))
        mic = await pilot.audio.publish(AudioFormat(48000, 1))

        async def push_media():
            for i in range(150):
                cam.push_frame(VideoFrame(160, 120, bytes([i % 256, 80, 160, 255]) * (160 * 120)))
                for _ in range(3):
                    await mic.push_frame(AudioFrame(48000, 1, bytes(960)))  # 10 ms of silence
                await asyncio.sleep(0.03)

        pusher = asyncio.ensure_future(push_media())
        line = await dev.wait(lambda l: l.startswith("video-frames"), timeout=15)
        check(line == "video-frames 160x120", "the device receives the pilot's video frames", line or "")
        line = await dev.wait(lambda l: l.startswith("audio-frames"), timeout=15)
        check(line is not None and line.startswith("audio-frames 48000"), "the device receives the pilot's sound", line or "")
        pusher.cancel()
        await cam.stop()
        await mic.stop()

        # ---- e-stop, while the pilot keeps driving
        sent = {}
        async def keep_driving(conn):
            try:
                while True:
                    await conn.data.send("drive", '{"l":1}')
                    sent[conn.identity] = sent.get(conn.identity, 0) + 1
                    await asyncio.sleep(0.05)
            except DroidHubError as e:
                print(f"    pilot: drive stopped: {e.code}", flush=True)
            except asyncio.CancelledError:
                raise
            except Exception as e:  # noqa: BLE001
                print(f"    pilot: drive failed: {e!r}", flush=True)

        m = dev.mark()
        driving = asyncio.ensure_future(keep_driving(pilot))
        await dev.wait(lambda l: l.startswith("drive pilot"), since=m)
        await dh.room(rid).estop("e2e")
        line = await dev.wait(lambda l: l.startswith("estop"), since=m)
        check(line == "estop e2e", "ESTOP-3: the device sees the e-stop with its reason", line or "")
        check(await dev.wait(lambda l: l == "stop estop", since=m) is not None, "FS-4: the e-stop stops the failsafe")
        await driving
        m = dev.mark()
        try:
            await pilot.data.send("cmd", "send")
            check(False, "ESTOP-2: sending fails while e-stopped (pilot)")
        except DroidHubError as e:
            check(e.code == "estopped", "ESTOP-2: sending fails while e-stopped (pilot)", e.code)
        await dh.room(rid).clear_estop()
        line = await dev.wait(lambda l: l == "estop cleared", since=m)
        check(line is not None, "ESTOP-3: clearing it emits null")
        await asyncio.sleep(1.0)
        m = dev.mark()
        await pilot.data.send("cmd", "send")
        line = await dev.wait(lambda l: l.startswith("send "), since=m)
        check(line == "send ok", "the device sends again once it's cleared", line or "")

        # ---- capabilities follow the server
        m = dev.mark()
        await dh.room(rid).participants.update("rover", can=["video.publish", "video.receive", "audio.receive"])
        line = await dev.wait(lambda l: l.startswith("can "), since=m)
        check(line is not None and "data.publish" not in line, "CAP-1: taking data.publish away reaches the device", line or "")
        m = dev.mark()
        await pilot.data.send("cmd", "send")
        line = await dev.wait(lambda l: l.startswith("send "), since=m)
        check(line == "send insufficient_capability", "CAP-3: then sending fails locally", line or "")

        # ---- the pilot leaving mid-drive, then removal mid-drive
        await dh.room(rid).participants.update("rover", can=["video.publish", "video.receive", "audio.receive", "data.publish"])
        m = dev.mark()
        driving = asyncio.ensure_future(keep_driving(pilot))
        await dev.wait(lambda l: l.startswith("drive pilot"), since=m)
        driving.cancel()
        await pilot.disconnect()
        line = await dev.wait(lambda l: l.startswith("left "), since=m)
        check(line == "left pilot", "the device sees the pilot leave", line or "")
        line = await dev.wait(lambda l: l.startswith("stop "), since=m)
        check(line in ("stop sender_left", "stop timeout"), "FS-3: the driver leaving stops it", line or "")

        # The server drives now (REST, no connection): its messages come from nobody (DATA-4).
        async def server_driving():
            while True:
                await dh.room(rid).data.send("drive", '{"l":1}')
                await asyncio.sleep(0.1)

        m = dev.mark()
        driving = asyncio.ensure_future(server_driving())
        line = await dev.wait(lambda l: l.startswith("drive "), since=m)
        check(line is not None and line.startswith("drive ? "), "DATA-4: a server's message has no sender", line or "")
        check(await dev.wait(lambda l: l == "hold-resume", since=m) is not None, "FS-5: input resumes a failsafe with no timer")
        # Once a removal is asked for, the media server stops forwarding data to the
        # connection, about 8 s before it ends it: the 300 ms failsafe times out first.
        await dh.room(rid).participants.remove("rover")
        line = await dev.wait(lambda l: l.startswith("disconnected"), since=m, timeout=20)
        check(line == "disconnected removed", "LINK-4: removal ends it with reason removed", line or "")
        line = await dev.wait(lambda l: l.startswith("hold-stop"), since=m, timeout=5)
        check(line == "hold-stop disconnected", "FS-4: the end of the connection stops the failsafe", line or "")
        driving.cancel()
        await asyncio.wait_for(proc.wait(), 10)
        check(proc.returncode == 0, "the device exits cleanly", str(proc.returncode))
    finally:
        if proc.returncode is None:
            proc.kill()
        try:
            await dh.room(rid).delete()
        except Exception:
            pass
        await dh.aclose()

    passed = sum(1 for r in results if r)
    print(f"\n{passed} of {len(results)} passed")
    sys.exit(0 if passed == len(results) else 1)


asyncio.run(main())
