# Copyright Jerily LTD. All Rights Reserved.
# SPDX-License-Identifier: MIT

"""Local WS/WSS peer. Write the ports and ephemeral cert to stdout, exit on stdin EOF."""

import base64
import hashlib
import os
import ssl
import struct
import subprocess
import sys
import tempfile
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path


def frame(opcode, payload, final=True):
    head = bytes([opcode | (128 if final else 0)])
    size = len(payload)
    if size < 126:
        return head + bytes([size]) + payload
    if size < 65536:
        return head + struct.pack("!BH", 126, size) + payload
    return head + struct.pack("!BQ", 127, size) + payload


class Peer(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    timeout = 8

    def log_message(self, *args):
        pass

    def receive(self):
        head = self.rfile.read(2)
        if not head:
            raise EOFError
        opcode, size = head
        if not size & 128:
            raise ValueError("unmasked client frame")
        size &= 127
        if size == 126:
            size = struct.unpack("!H", self.rfile.read(2))[0]
        elif size == 127:
            size = struct.unpack("!Q", self.rfile.read(8))[0]
        mask = self.rfile.read(4)
        data = self.rfile.read(size)
        if len(data) != size:
            raise EOFError
        return opcode & 15, bytes(b ^ mask[i % 4] for i, b in enumerate(data))

    def handle(self):
        try:
            super().handle()
        except (EOFError, ConnectionError, TimeoutError, ssl.SSLError):
            pass  # Includes TLS verification failure before the HTTP request.

    def do_GET(self):
        self.close_connection = True
        if self.path == "/stall":
            self.rfile.read(1)
            return
        if self.path == "/reject":
            self.send_error(403)
            return
        if self.path == "/http":
            self.send_response(200)
            self.send_header("Content-Length", "2")
            self.send_header("Set-Cookie", "fixture=ok; Path=/")
            self.send_header("Connection", "close")
            self.end_headers()
            self.wfile.write(b"ok")
            return
        keys = self.headers.get_all("Sec-WebSocket-Key", [])
        if (self.headers.get("Upgrade", "").lower() != "websocket"
                or len(keys) != 1 or len(base64.b64decode(keys[0], validate=True)) != 16
                or self.headers.get("Sec-WebSocket-Version") != "13"):
            self.send_error(400)
            return
        key = keys[0]
        protocol = self.headers.get("Sec-WebSocket-Protocol", "").replace(" ", "")
        if self.path == "/protocol" and protocol != "one,two":
            self.send_error(400)
            return
        challenge = "incorrect" if self.path == "/badaccept" else key
        digest = hashlib.sha1((challenge + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").encode())
        self.send_response_only(101, "Switching Protocols")
        if self.path != "/missingupgrade":
            self.send_header("Upgrade", "websocket")
        if self.path != "/missingconnection":
            self.send_header("Connection", "keep-alive, Upgrade" if self.path == "/key" else "Upgrade")
        self.send_header("Sec-WebSocket-Accept", base64.b64encode(digest.digest()).decode())
        if self.path in ("/protocol", "/unexpected"):
            self.send_header("Sec-WebSocket-Protocol", "two")
        if self.path == "/extension":
            self.send_header("Sec-WebSocket-Extensions", "permessage-deflate")
        self.end_headers()
        send = self.wfile.write
        if self.path == "/fragment":
            # A UTF-8 character crosses frame boundaries. Ping before the final
            # fragment to verify that control frames do not corrupt the message.
            send(frame(1, b"a\xe2", False) + frame(9, b"probe") + frame(0, b"\x82\xacb"))
            if self.receive() == (10, b"probe"):
                send(frame(2, b"\0\xff", False) + frame(0, b"\x80"))
        elif self.path == "/key":
            send(frame(1, key.encode()))
        elif self.path == "/headers":
            send(frame(1, self.headers.get("X-Test", "missing").encode()))
        elif self.path == "/cookies":
            send(frame(1, self.headers.get("Cookie", "missing").encode()))
        elif self.path == "/burst":
            send(frame(1, b"first") + frame(1, b"second"))
        elif self.path == "/close":
            send(frame(8, struct.pack("!H", 4001) + "bye \u20ac".encode()))
            self.receive()
            return
        elif self.path == "/disconnect":
            return
        elif self.path == "/invalid":
            send(frame(1, b"\xff"))
        elif self.path == "/badclose":
            send(frame(8, b"\x00"))
        while True:
            opcode, data = self.receive()
            if opcode == 8:
                if self.path == "/noack":
                    self.rfile.read(1)
                else:
                    send(frame(8, data))
                return
            send(frame(10 if opcode == 9 else opcode, data))


def start(context=None):
    server = ThreadingHTTPServer(("127.0.0.1", 0), Peer)
    if context:
        server.socket = context.wrap_socket(server.socket, server_side=True)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    return server.server_port


with tempfile.TemporaryDirectory() as directory:
    cert, key = Path(directory) / "cert.pem", Path(directory) / "key.pem"
    subprocess.run(["openssl", "req", "-x509", "-config", os.devnull, "-newkey", "rsa:2048", "-nodes",
                    "-days", "1", "-subj", "/CN=localhost", "-addext", "subjectAltName=IP:127.0.0.1",
                    "-keyout", key, "-out", cert], check=True, stderr=subprocess.PIPE)
    tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    tls.load_cert_chain(cert, key)
    print(start(), start(tls))
    print(cert, flush=True)
    sys.stdin.buffer.read()
