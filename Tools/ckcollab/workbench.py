"""Talks to the Workbench plugin over Workbench's local NET API.

The NET API call is tiny; the actual data goes through two text files in the
Workbench profile, which avoids script string limits and large JSON payloads.
"""

from __future__ import annotations

import json
import socket
import struct
from pathlib import Path

NETAPI_PORT = 5775
HANDLER = "CKC_Sync"


class WorkbenchError(Exception):
    pass


def _pascal(text: str) -> bytes:
    raw = text.encode("utf-8")
    return struct.pack("<i", len(raw)) + raw


def _read_pascal(data: bytes, offset: int) -> tuple[str, int]:
    if offset + 4 > len(data):
        raise WorkbenchError("truncated answer from Workbench")
    (length,) = struct.unpack_from("<i", data, offset)
    offset += 4
    if length < 0 or offset + length > len(data):
        raise WorkbenchError("truncated answer from Workbench")
    return data[offset:offset + length].decode("utf-8", "replace"), offset + length


class Workbench:
    def __init__(self, host: str = "127.0.0.1", port: int = NETAPI_PORT, timeout: float = 180.0):
        self.host, self.port, self.timeout = host, port, timeout
        self.directory: Path | None = None

    def call(self, function: str, params: dict) -> dict:
        payload = json.dumps({"APIFunc": function, **params})
        request = struct.pack("<i", 1) + _pascal("CKCollab") + _pascal("JsonRPC") + _pascal(payload)
        chunks = []
        with socket.create_connection((self.host, self.port), timeout=self.timeout) as sock:
            sock.sendall(request)
            sock.shutdown(socket.SHUT_WR)
            while chunk := sock.recv(65536):
                chunks.append(chunk)
        data = b"".join(chunks)
        status, offset = _read_pascal(data, 0)
        body, _ = _read_pascal(data, offset) if offset < len(data) else ("", offset)
        try:
            answer = json.loads(body.rstrip("\x00") or "null")
        except ValueError:
            answer = None
        if not isinstance(answer, dict) or "ckc" not in answer:
            raise WorkbenchError(f"Workbench: {status or 'no answer'}")
        return answer

    def hello(self) -> Path:
        """Returns the folder used to exchange files with the plugin."""
        self.directory = Path(self.call(HANDLER, {"input": 0})["dir"])
        self.directory.mkdir(parents=True, exist_ok=True)
        return self.directory

    def sync(self, lines: list[str]) -> list[str]:
        if self.directory is None:
            self.hello()
        assert self.directory is not None
        (self.directory / "in.txt").write_bytes("".join(line + "\n" for line in lines).encode("utf-8"))
        answer = self.call(HANDLER, {"input": 1})
        if answer.get("status") != "ok":
            raise WorkbenchError(answer.get("message", "plugin error"))
        text = (self.directory / "out.txt").read_bytes().decode("utf-8", "replace").removeprefix("\ufeff")
        # split on newlines only: str.splitlines() would also cut inside values
        lines = text.split("\n")
        if lines and not lines[-1]:
            lines.pop()
        return [line.rstrip("\r") for line in lines]
