"""Test event wakeups and stalled sockets after scripts/build.ps1 -Test."""
import base64
import hashlib
import json
from pathlib import Path
import socket
import subprocess
import threading
import time


def receive(stream):
    try:
        header = stream.read(2)
    except ConnectionResetError:
        return None  # WinHTTP cancels pending reads on timeout and unload.
    if not header or header[0] == 0x88:
        return None
    assert header[0] == 0x81 and header[1] & 0x80
    size = header[1] & 127
    if size == 126:
        size = int.from_bytes(stream.read(2), "big")
    mask = stream.read(4)
    return bytes(b ^ mask[i % 4] for i, b in enumerate(stream.read(size))).decode()


def send(peer, data):
    payload = json.dumps(data).encode()
    length = bytes([len(payload)]) if len(payload) < 126 else b"\x7e" + len(payload).to_bytes(2, "big")
    peer.sendall(b"\x81" + length + payload)


class MockWM:
    def __init__(self, mode):
        self.mode = mode
        self.handshakes = 0
        self.redirected = False
        self.queries = 0
        self.initial = threading.Event()
        self.focus = "1"
        self.pushed = None

    def handle(self, peer):
        with peer, peer.makefile("rb") as stream:
            peer.settimeout(8)
            headers = []
            for line in stream:
                if line.startswith(b"GET /redirected "):
                    self.redirected = True
                if line == b"\r\n":
                    break
                if line.lower().startswith(b"sec-websocket-key:"):
                    headers.append(line)
            if not headers:
                return
            self.handshakes += 1
            if self.mode == "--handshake-port":
                try:
                    stream.read(1)
                except ConnectionResetError:
                    pass  # Cancelling the pending upgrade closes the TCP stream.
                return
            if self.mode == "--redirect-port":
                port = peer.getsockname()[1]
                peer.sendall(f"HTTP/1.1 302 Found\r\nLocation: http://127.0.0.1:{port}/redirected\r\nContent-Length: 0\r\nConnection: close\r\n\r\n".encode())
                return
            key = headers[0].split(b":", 1)[1].strip()
            accept = base64.b64encode(hashlib.sha1(key + b"258EAFA5-E914-47DA-95CA-C5AB0DC85B11").digest())
            peer.sendall(b"HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: " + accept + b"\r\n\r\n")
            while command := receive(stream):
                if self.mode == "--stall-port":
                    continue
                if command.startswith("sub -e "):
                    assert "focus_changed" in command
                    if self.mode == "--fallback-port":
                        send(peer, {"success": False, "error": "unsupported"})
                        continue
                    send(peer, {"success": True, "data": {"subscriptionId": "test"}})
                    if self.mode == "--idle-port":
                        continue
                    assert self.initial.wait(2)
                    time.sleep(0.15)  # Let initial subscription reconciliation finish.
                    self.focus = "2"
                    self.pushed = time.perf_counter()
                    send(peer, {"messageType": "event_subscription", "data": {"eventType": "focus_changed"}})
                elif command == "query monitors":
                    self.queries += 1
                    if self.mode == "--fallback-port" and self.initial.is_set() and self.focus == "1":
                        self.focus = "2"
                    if self.pushed is not None:
                        elapsed = (time.perf_counter() - self.pushed) * 1000
                        self.pushed = None
                        print(f"Mock event to snapshot request in {elapsed:.2f} ms", flush=True)
                    ws = {"type": "workspace", "id": self.focus, "name": self.focus, "hasFocus": True}
                    send(peer, {"success": True, "data": {"monitors": [{"x": 0, "y": 0, "children": [ws]}]}})
                    self.initial.set()
                elif command == "command focus --workspace=3":
                    self.focus = "3"
                    send(peer, {"success": True})  # No event. The click itself must wake the client.
                else:
                    raise AssertionError(command)

    def serve(self, listener):
        while True:
            try:
                peer, _ = listener.accept()
            except OSError:
                return
            threading.Thread(target=self.handle, args=(peer,), daemon=True).start()


for mode in ("--wake-port", "--fallback-port", "--stall-port",
             "--handshake-port", "--redirect-port", "--idle-port"):
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        listener.listen()
        server = MockWM(mode)
        threading.Thread(target=server.serve, args=(listener,), daemon=True).start()
        subprocess.run(
            [str(Path(__file__).resolve().parents[1] / "build" / "tests.exe"), mode, str(listener.getsockname()[1])],
            timeout=12, check=True,
        )
        assert server.handshakes, "mock handshake never reached the server"
        assert not server.redirected, "client followed an HTTP redirect"
        if mode == "--idle-port":
            assert 1 <= server.queries <= 2, f"unexpected idle queries: {server.queries}"
