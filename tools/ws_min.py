#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""极简 WebSocket 客户端（RFC 6455 子集）

只实现测试需要的最小能力：握手、收文本帧、回 pong、关闭。
不引第三方库，避免服务器上装不了 websockets 就测不了。
"""
import base64
import hashlib
import json
import os
import socket
import struct

GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"


class MiniWS:
    def __init__(self, host, port, path="/ws/live", timeout=8):
        self.sock = socket.create_connection((host, port), timeout=timeout)
        self.sock.settimeout(timeout)
        self.buf = b""
        self._handshake(host, port, path)

    def _handshake(self, host, port, path):
        key = base64.b64encode(os.urandom(16)).decode()
        req = (
            "GET %s HTTP/1.1\r\n"
            "Host: %s:%d\r\n"
            "Upgrade: websocket\r\n"
            "Connection: Upgrade\r\n"
            "Sec-WebSocket-Key: %s\r\n"
            "Sec-WebSocket-Version: 13\r\n\r\n"
        ) % (path, host, port, key)
        self.sock.sendall(req.encode())

        head = b""
        while b"\r\n\r\n" not in head:
            chunk = self.sock.recv(1024)
            if not chunk:
                raise RuntimeError("握手阶段连接被关闭")
            head += chunk
        head, self.buf = head.split(b"\r\n\r\n", 1)

        first = head.split(b"\r\n")[0]
        if b"101" not in first:
            raise RuntimeError("握手失败: %r" % first)

        expect = base64.b64encode(
            hashlib.sha1((key + GUID).encode()).digest()).decode()
        if expect.encode() not in head:
            raise RuntimeError("Sec-WebSocket-Accept 校验失败")

    # ---------- 收 ----------
    def _read(self, n):
        while len(self.buf) < n:
            chunk = self.sock.recv(4096)
            if not chunk:
                raise RuntimeError("连接被关闭")
            self.buf += chunk
        out, self.buf = self.buf[:n], self.buf[n:]
        return out

    def recv_frame(self):
        b0, b1 = self._read(2)
        opcode = b0 & 0x0F
        masked = b1 & 0x80
        ln = b1 & 0x7F
        if ln == 126:
            ln = struct.unpack(">H", self._read(2))[0]
        elif ln == 127:
            ln = struct.unpack(">Q", self._read(8))[0]
        mask = self._read(4) if masked else None
        data = self._read(ln) if ln else b""
        if mask:
            data = bytes(b ^ mask[i % 4] for i, b in enumerate(data))
        return opcode, data

    def recv_json(self):
        """读到一条文本帧为止；ping 自动回 pong"""
        while True:
            opcode, data = self.recv_frame()
            if opcode == 0x1:
                return json.loads(data.decode())
            if opcode == 0x9:
                self._send_frame(0xA, data)
                continue
            if opcode == 0x8:
                raise RuntimeError("服务端关闭了连接")

    # ---------- 发（客户端必须加掩码）----------
    def _send_frame(self, opcode, payload=b""):
        mask = os.urandom(4)
        masked = bytes(b ^ mask[i % 4] for i, b in enumerate(payload))
        header = bytes([0x80 | opcode])
        if len(payload) < 126:
            header += bytes([0x80 | len(payload)])
        elif len(payload) < 65536:
            header += bytes([0x80 | 126]) + struct.pack(">H", len(payload))
        else:
            header += bytes([0x80 | 127]) + struct.pack(">Q", len(payload))
        self.sock.sendall(header + mask + masked)

    def close(self):
        try:
            self._send_frame(0x8)
        finally:
            self.sock.close()
