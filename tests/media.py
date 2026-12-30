"""
Media test: encoded video and sound through a real media server, with no
DroidHub account. Starts livekit-server (on the PATH, or LIVEKIT_SERVER) and a
stand-in for the two API calls a stream key makes and the data service, both on
this machine only, then runs the C++ test against them.

    python3 tests/media.py build/droidhub_media_test
"""

import base64
import hashlib
import hmac
import json
import os
import select
import shutil
import socket
import subprocess
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

KEY, SECRET = "devkey", "only-for-this-test-on-this-machine-00"
CAN = ["video.publish", "video.receive", "audio.publish", "audio.receive", "data.publish"]
# A room's settings as the API sends them by default.
MEDIA = {
    "video": {
        "resolution": "720p",
        "width": 1280,
        "height": 720,
        "framerate": 30,
        "maxBitrateKbps": 1700,
        "codec": "auto",
        "simulcast": True,
        "priority": "balanced",
    },
    "audio": {"quality": "speech", "maxBitrateKbps": 24, "dtx": True},
}


def free_port(kind):
    with socket.socket(socket.AF_INET, kind) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def b64(raw):
    return base64.urlsafe_b64encode(raw).rstrip(b"=").decode()


def media_token(identity):
    now = int(time.time())
    claims = {
        "iss": KEY,
        "sub": identity,
        "nbf": now - 60,
        "exp": now + 600,
        "metadata": json.dumps({"can": CAN, "camera": "main"}),
        "video": {"roomJoin": True, "room": "media", "canPublish": True, "canSubscribe": True, "canPublishData": True},
    }
    body = b64(b'{"alg":"HS256","typ":"JWT"}') + "." + b64(json.dumps(claims).encode())
    return body + "." + b64(hmac.new(SECRET.encode(), body.encode(), hashlib.sha256).digest())


def stand_in(media_url):
    """
    Answers whoami and connect the way the API does for a stream key,
    dh_sk_<identity>, and holds the data connections open.
    """

    class Api(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, *args):
            pass

        def answer(self, doc, status=200):
            raw = json.dumps(doc).encode()
            self.send_response(status)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(raw)))
            self.end_headers()
            self.wfile.write(raw)

        def do_GET(self):
            if self.headers.get("Upgrade", "").lower() == "websocket":
                self.data_link()
            else:
                self.answer({"kind": "stream", "roomId": "media", "can": CAN})

        def data_link(self):
            """The least a data service does: lets the connection in, and says it's still there."""
            self.close_connection = True
            accept = hashlib.sha1((self.headers["Sec-WebSocket-Key"] + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").encode())
            self.send_response(101)
            self.send_header("Upgrade", "websocket")
            self.send_header("Connection", "Upgrade")
            self.send_header("Sec-WebSocket-Accept", base64.b64encode(accept.digest()).decode())
            self.end_headers()

            def say(doc):
                raw = json.dumps(doc).encode()
                length = bytes([len(raw)]) if len(raw) < 126 else b"\x7e" + len(raw).to_bytes(2, "big")
                self.wfile.write(b"\x81" + length + raw)

            identity = self.path.rsplit("=", 1)[1]
            say({"t": "ready", "room": "media", "identity": identity, "can": CAN, "paused": None, "participants": [], "ticket": "t"})
            while True:
                if not select.select([self.connection], [], [], 2)[0]:
                    say({"t": "hb"})
                    continue
                head = self.take(2)
                if len(head) < 2 or head[0] & 15 == 8:
                    return
                size = head[1] & 127
                if size > 125:
                    size = int.from_bytes(self.take(2 if size == 126 else 8), "big")
                self.take(4 + size)

        def take(self, size):
            return self.connection.recv(size, socket.MSG_WAITALL)

        def do_POST(self):
            self.rfile.read(int(self.headers.get("Content-Length") or 0))
            identity = self.headers["Authorization"].rsplit("dh_sk_", 1)[1]
            self.answer(
                {
                    "data": {
                        "kind": "websocket",
                        "url": f"ws://{self.headers['Host']}/v1/connect?identity={identity}",
                        "token": "t",
                    },
                    "transport": {"kind": "livekit", "url": media_url, "token": media_token(identity)},
                    "room": {"id": "media"},
                    "identity": identity,
                    "can": CAN,
                    "video": "main",
                    "expiresAt": "",
                    "media": MEDIA,
                }
            )

    server = ThreadingHTTPServer(("127.0.0.1", 0), Api)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    return f"http://127.0.0.1:{server.server_port}"


def wait_for(port, process):
    end = time.monotonic() + 15
    while time.monotonic() < end and process.poll() is None:
        try:
            socket.create_connection(("127.0.0.1", port), 1).close()
            return
        except OSError:
            time.sleep(0.1)
    sys.exit("livekit-server didn't start")


def main():
    binary = os.environ.get("LIVEKIT_SERVER") or shutil.which("livekit-server")
    if not binary:
        sys.exit("livekit-server isn't on the PATH: https://github.com/livekit/livekit/releases")
    print(subprocess.run([binary, "--version"], capture_output=True, text=True).stdout.strip(), flush=True)
    port = free_port(socket.SOCK_STREAM)
    config = {
        "port": port,
        "bind_addresses": ["127.0.0.1"],
        "rtc": {
            "tcp_port": free_port(socket.SOCK_STREAM),
            "udp_port": free_port(socket.SOCK_DGRAM),
            "node_ip": "127.0.0.1",
            "use_external_ip": False,
            "enable_loopback_candidate": True,
        },
        "keys": {KEY: SECRET},
        "logging": {"level": "error"},
    }
    # JSON is YAML too.
    media = subprocess.Popen([binary, "--config-body", json.dumps(config)])
    try:
        wait_for(port, media)
        env = dict(os.environ, DROIDHUB_BASE_URL=stand_in(f"ws://127.0.0.1:{port}"))
        return subprocess.run([os.path.abspath(sys.argv[1])], env=env, timeout=300).returncode
    finally:
        media.kill()
        media.wait()


if __name__ == "__main__":
    sys.exit(main())
