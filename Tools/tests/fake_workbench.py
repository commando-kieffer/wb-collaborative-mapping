"""A stand-in for Workbench + the plugin, speaking the same NET API and file
protocol as Scripts/WorkbenchGame/CKCollab. Used to test client and server."""

from __future__ import annotations

import json
import socketserver
import struct
import threading
import uuid
from pathlib import Path


def covers(locked: str, layer: str) -> bool:
    return bool(locked) and (layer == locked or layer.startswith(locked + "/"))


class FakeWorld:
    def __init__(self, directory: Path, world: str = "Worlds/Test/test.ent"):
        self.directory = directory
        self.directory.mkdir(parents=True, exist_ok=True)
        self.world = world
        self.lock = threading.Lock()
        self.instance = uuid.uuid4().hex
        self.layers: set[str] = {"default"}
        self.objects: dict[int, list] = {}   # local key -> [layer, record]
        self.ids: dict[int, str] = {}        # local key -> shared id
        self.base: dict[str, tuple] = {}     # shared id -> (layer, record) last synced
        self.held = ""
        self.commands: list[str] = []
        self.header: dict = {}
        self._next = 0
        self.server = None

    # ---- what a mapper does in the editor
    def add(self, layer: str, record: str) -> int:
        with self.lock:
            self._next += 1
            self.objects[self._next] = [layer, record]
            self.layers.add(layer)
            return self._next

    def edit(self, key: int, record: str) -> None:
        with self.lock:
            self.objects[key][1] = record

    def remove(self, key: int) -> None:
        with self.lock:
            del self.objects[key]

    def command(self, *parts: str) -> None:
        with self.lock:
            self.commands.append("\t".join(parts))

    def content(self) -> set:
        with self.lock:
            return {(layer, record) for layer, record in self.objects.values()}

    def key_of(self, record: str) -> int:
        with self.lock:
            return next(k for k, v in self.objects.items() if v[1] == record)

    # ---- the plugin
    def _put(self, out: list, entity_id: str, layer: str, record: str) -> None:
        out.append(f"PUT\t{entity_id}\t{layer}")
        out.extend(record.split("\n"))
        out.append("END")

    def _key_for(self, entity_id: str) -> int | None:
        return next((k for k, v in self.ids.items() if v == entity_id and k in self.objects), None)

    def _apply(self, ops: list) -> None:
        for op in ops:
            if op[0] == "d":
                key = self._key_for(op[1])
                if key is not None:
                    del self.objects[key]
                    del self.ids[key]
                self.base.pop(op[1], None)
                continue
            _, entity_id, layer, record = op
            key = self._key_for(entity_id)
            if key is None:
                self._next += 1
                key = self._next
                self.ids[key] = entity_id
            self.objects[key] = [layer, record]
            self.layers.add(layer)
            self.base[entity_id] = (layer, record)

    def _scan(self, out: list, held: str) -> None:
        if not held:
            return
        for key, (layer, record) in self.objects.items():
            entity_id = self.ids.get(key)
            if entity_id is None:
                if not covers(held, layer):
                    continue
                entity_id = self.ids[key] = uuid.uuid4().hex
            elif not (covers(held, layer) or covers(held, self.base.get(entity_id, ("",))[0])):
                continue
            if self.base.get(entity_id) != (layer, record):
                self.base[entity_id] = (layer, record)
                self._put(out, entity_id, layer, record)
        alive = {self.ids.get(k) for k in self.objects}
        for entity_id, (layer, _) in list(self.base.items()):
            if entity_id not in alive and covers(held, layer):
                del self.base[entity_id]
                out.append("DEL\t" + entity_id)

    def _reconcile(self, out: list, ops: list, force: bool) -> bool:
        wanted = {op[1]: (op[2], op[3]) for op in ops if op[0] == "p"}
        pool: dict[tuple, list] = {}
        for key, value in self.objects.items():
            pool.setdefault(tuple(value), []).append(key)
        matched: dict[int, str] = {}
        for entity_id, value in wanted.items():
            if pool.get(value):
                matched[pool[value].pop()] = entity_id
        extra = [k for k in self.objects if k not in matched]
        if len(extra) > max(20, 0.3 * len(self.objects)) and not force:
            out.append(f"BLOCKED\t{len(extra)}\t{len(wanted) - len(matched)}")
            return False
        for key in extra:
            del self.objects[key]
        self.ids = dict(matched)
        self.base = {i: wanted[i] for i in matched.values()}
        have = set(matched.values())
        self._apply([["p", i, *v] for i, v in wanted.items() if i not in have])
        return True

    def handle(self, lines: list[str]) -> list[str]:
        with self.lock:
            ops, flags, target, record = [], set(), None, None
            header = {"MEMBER": [], "LOCK": {}, "LAYER": []}
            for line in lines:
                if record is not None:
                    if line == "END":
                        ops[-1].append("\n".join(record))
                        record = None
                    else:
                        record.append(line)
                    continue
                head, _, rest = line.partition("\t")
                if head == "PUT":
                    entity_id, _, layer = rest.partition("\t")
                    ops.append(["p", entity_id, layer])
                    record = []
                elif head == "DEL":
                    ops.append(["d", rest])
                elif head == "HELD":
                    target = rest
                elif head in ("RECONCILE", "FORCE", "SEED", "END_SESSION"):
                    flags.add(head)
                elif head == "LOCK":
                    layer, _, user = rest.partition("\t")
                    header["LOCK"][layer] = user
                elif head in ("MEMBER", "LAYER"):
                    header[head].append(rest)
                else:
                    header[head] = rest
            self.header = header
            self.layers.update(header["LAYER"])

            out = ["INSTANCE\t" + self.instance]
            if self.world:
                out.append("WORLD\t" + self.world)
            out += ["CMD\t" + c for c in self.commands]
            self.commands = []
            if not self.world:
                return out
            if "END_SESSION" in flags:
                self.held = ""
            elif "SEED" in flags:
                for layer in sorted(self.layers):
                    out.append("LAYER\t" + layer)
                for key, (layer, text) in self.objects.items():
                    entity_id = self.ids.setdefault(key, uuid.uuid4().hex)
                    self.base[entity_id] = (layer, text)
                    self._put(out, entity_id, layer, text)
                out.append("APPLIED")
            elif "RECONCILE" in flags:
                self.held = ""
                if self._reconcile(out, ops, "FORCE" in flags):
                    self.held = target or ""
                    out.append("APPLIED")
            elif target is not None:
                if target != self.held:
                    self._scan(out, self.held)
                self._apply(ops)
                if target != self.held:
                    # what is in the newly locked layer is the baseline
                    for key, (layer, text) in self.objects.items():
                        if covers(target, layer) and key in self.ids:
                            self.base[self.ids[key]] = (layer, text)
                    self.held = target
                self._scan(out, self.held)
                out.append("APPLIED")
            return out

    # ---- NET API
    def start(self) -> int:
        world = self

        class Handler(socketserver.BaseRequestHandler):
            def handle(self):
                data = b""
                while chunk := self.request.recv(65536):
                    data += chunk
                offset, strings = 4, []
                while offset < len(data):
                    (length,) = struct.unpack_from("<i", data, offset)
                    strings.append(data[offset + 4:offset + 4 + length].decode())
                    offset += 4 + length
                payload = json.loads(strings[2])
                answer = {"ckc": 1, "dir": str(world.directory), "status": "ok"}
                if payload["input"] == 1:
                    lines = (world.directory / "in.txt").read_text(encoding="utf-8").splitlines()
                    out = world.handle(lines)
                    (world.directory / "out.txt").write_bytes("".join(l + "\r\n" for l in out).encode())
                response = b""
                for text in ("Ok", json.dumps(answer)):
                    raw = text.encode()
                    response += struct.pack("<i", len(raw)) + raw
                self.request.sendall(response)

        self.server = socketserver.ThreadingTCPServer(("127.0.0.1", 0), Handler)
        self.server.daemon_threads = True
        threading.Thread(target=self.server.serve_forever, daemon=True).start()
        return self.server.server_address[1]

    def stop(self) -> None:
        if self.server:
            self.server.shutdown()
            self.server.server_close()
