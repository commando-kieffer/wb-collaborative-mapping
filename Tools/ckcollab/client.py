"""Background companion of the Workbench plugin.

Every tick it asks the plugin for local changes in the locked layer, sends them
to the server, and hands the plugin what the others changed. It keeps no state
on disk: after a restart it simply reconciles the world with the server again.
"""

from __future__ import annotations

import argparse
import asyncio
import logging
import os
import socket
import ssl
import sys
import time
from dataclasses import dataclass, field, replace
from pathlib import Path

from websockets.asyncio.client import connect
from websockets.exceptions import ConnectionClosed, InvalidHandshake, InvalidURI

from . import common
from .workbench import NETAPI_PORT, Workbench, WorkbenchError

log = logging.getLogger("ckcollab.client")

TICK_SECONDS = 1.0
MAX_TICK_SECONDS = 10.0
APPLY_PER_TICK = 300
WORKBENCH_GONE_SECONDS = 120.0
INSTANCE_PORT = 47611


class Reconnect(Exception):
    def __init__(self, full: bool = False, delay: float = 0.0):
        super().__init__()
        self.full, self.delay = full, delay


class Stop(Exception):
    pass


@dataclass(frozen=True)
class SessionConfig:
    server: str
    session: str = ""  # empty: ask the server for a new one (create)
    create: bool = False
    overwrite: bool = False
    fingerprint: str = ""


def read_session(path: Path) -> SessionConfig | None:
    try:
        text = path.read_text(encoding="utf-8", errors="replace")
    except FileNotFoundError:
        return None
    values = dict(line.split("=", 1) for line in text.splitlines() if "=" in line)
    server, session = values.get("server", "").strip(), values.get("session", "").strip()
    create = values.get("create", "0").strip() == "1"
    if not server or not (session or create):
        return None
    if not server.startswith("wss://"):
        server = "wss://" + server.split("://")[-1]
    return SessionConfig(
        server, common.parse_session_id(session) or session, create and not session,
        values.get("overwrite", "0").strip() == "1",
        values.get("fingerprint", "").strip().lower().replace(":", "").removeprefix("sha256"),
    )


@dataclass
class Report:
    """What the plugin wrote back."""
    instance: str = ""
    world: str = ""
    commands: list = field(default_factory=list)
    changes: list = field(default_factory=list)
    layers: list = field(default_factory=list)
    warnings: list = field(default_factory=list)
    applied: bool = False
    more: bool = False
    blocked: tuple | None = None


def parse_report(lines: list[str]) -> Report:
    report = Report()
    record: list[str] | None = None
    entity = layer = ""
    for line in lines:
        if record is not None:
            if line == "END":
                report.changes.append(["p", entity, layer, "\n".join(record)])
                record = None
            else:
                record.append(line)
            continue
        head, _, rest = line.partition("\t")
        if head == "PUT":
            entity, _, layer = rest.partition("\t")
            record = []
        elif head == "DEL":
            report.changes.append(["d", rest])
        elif head == "INSTANCE":
            report.instance = rest
        elif head == "WORLD":
            report.world = rest
        elif head == "CMD":
            report.commands.append(tuple(rest.split("\t")))
        elif head == "LAYER":
            report.layers.append(rest)
        elif head == "WARN":
            report.warnings.append(rest)
        elif head == "APPLIED":
            report.applied = True
        elif head == "MORE":
            report.more = True
        elif head == "BLOCKED":
            deletes, _, creates = rest.partition("\t")
            report.blocked = (int(deletes), int(creates or 0))
    return report


def op_lines(op: list) -> list[str]:
    if op[0] == "d":
        return ["DEL\t" + op[1]]
    return [f"PUT\t{op[1]}\t{op[2]}", *op[3].split("\n"), "END"]


def world_key(path: str) -> str:
    return path.replace("\\", "/").rsplit("/", 1)[-1].lower()


def batches(ops: list[list]):
    batch, size = [], 0
    for op in ops:
        batch.append(op)
        size += len(op[-1]) + 64
        if len(batch) >= common.BATCH_ENTITIES or size >= common.BATCH_BYTES:
            yield batch
            batch, size = [], 0
    if batch:
        yield batch


class Client:
    def __init__(self, workbench: Workbench, session_path: Path, tick: float = TICK_SECONDS,
                 key_path: Path | None = None):
        self.wb = workbench
        self.session_path = session_path
        self.tick_seconds = tick
        self.key = common.load_or_create_key(key_path or common.home_dir() / "id_ed25519")
        # survives reconnections
        self.session: SessionConfig | None = None
        self.session_stamp = 0
        self.instance = ""
        self.world = ""
        self.epoch = ""
        self.seq = 0
        self.held = ""
        self.need_full = True
        self.force = False
        self.overwrite_done = False
        self.pending_in: dict[str, list] = {}
        self.outbox: dict[str, list] = {}
        self.unacked: dict[int, list] = {}
        self.rid = 0
        self.status = "starting"
        self.workbench_lost: float | None = None
        self._reset_connection_state()

    def _reset_connection_state(self) -> None:
        self.user = ""
        self.owner = ""
        self.project_world = ""
        self.locks: dict[str, str] = {}
        self.members: list[str] = []
        self.layers: list[str] = []
        self.synced = False
        self.blocked = False
        self.requested: str | None = None   # lock asked for, not yet answered
        self.wanted: str | None = None      # the user's latest choice of layer
        self.releasing = False
        self.leaving = False
        self.resyncing = False
        self.plugin_held = ""

    def say(self, text: str) -> None:
        if text != self.status:
            log.info(text)
            self.status = text

    # ---------------------------------------------------------- plugin

    async def plugin(self, lines: list[str]) -> Report:
        try:
            out = await asyncio.to_thread(self.wb.sync, lines)
        except (OSError, WorkbenchError) as error:
            now = time.monotonic()
            self.workbench_lost = self.workbench_lost or now
            if now - self.workbench_lost > WORKBENCH_GONE_SECONDS:
                log.info("Workbench is gone, exiting")
                self.session_path.unlink(missing_ok=True)
                raise Stop from error
            raise
        self.workbench_lost = None
        report = parse_report(out)
        for warning in report.warnings:
            log.warning("plugin: %s", warning)
        return report

    def header(self) -> list[str]:
        session_id = self.session.session if self.session else ""
        lines = [f"ME\t{self.user}", f"STATUS\t{self.status}", f"SESSION\t{session_id}"]
        lines += [f"MEMBER\t{name}" for name in self.members]
        lines += [f"LAYER\t{layer}" for layer in self.layers]
        lines += [f"LOCK\t{layer}\t{user}" for layer, user in sorted(self.locks.items())]
        return lines

    def check_instance(self, report: Report) -> None:
        """A new plugin instance means scripts or world were reloaded: whatever
        we believed about the editor is void, so reconcile from scratch."""
        if report.world:
            self.world = report.world
        if not report.instance:
            return
        previous, self.instance = self.instance, report.instance
        if previous and previous != report.instance:
            log.info("editor was reloaded, resyncing")
            self.pending_in.clear()
            raise Reconnect(full=True)

    def take_commands(self, report: Report) -> None:
        for command in report.commands:
            name = command[0]
            if name == "lock" and len(command) > 1 and command[1]:
                self.wanted = command[1]  # the newest choice wins
            elif name == "release":
                self.releasing = bool(self.held) or self.requested is not None
                self.wanted = self.requested = None
            elif name == "leave":
                self.leaving = True
            elif name == "resync":
                self.resyncing = True
        self.next_request()

    def next_request(self) -> None:
        """Ask for the wanted layer once the previous request has its answer."""
        if self.requested is None and self.wanted is not None:
            if self.wanted == self.held:
                self.wanted = None
            else:
                self.requested = self.wanted

    def world_ok(self) -> bool:
        return not self.project_world or world_key(self.project_world) == world_key(self.world)

    # ---------------------------------------------------------- one tick

    async def tick(self, ws) -> float:
        """One exchange with the plugin. No HELD line means "report only": the
        plugin then neither scans nor touches layer locks."""
        started = time.monotonic()
        lines = self.header()
        ready = self.world_ok() and not self.blocked
        transition = self.requested is not None or self.releasing or self.leaving or self.resyncing
        target = "" if transition or self.need_full else self.held
        sent_ops: list[str] = []
        reconciling = ready and self.need_full and self.synced

        if reconciling:
            # server wins: the plugin makes the world match the full state
            lines.append("RECONCILE")
            if self.force:
                lines.append("FORCE")
            sent_ops = list(self.pending_in)
        elif ready and not self.need_full:
            sent_ops = list(self.pending_in)
            if not (target and target != self.plugin_held):
                sent_ops = sent_ops[:APPLY_PER_TICK]  # keep the editor responsive
        for entity_id in sent_ops:
            lines += op_lines(self.pending_in[entity_id])
        if reconciling or (ready and not self.need_full):
            lines.append("HELD\t" + target)

        report = await self.plugin(lines)
        self.check_instance(report)

        if report.blocked:
            self.blocked = True
            self.say(f"sync blocked: {report.blocked[0]} local objects are not on the server. "
                     "Use 'Resync from server' to discard them, or open the right world.")
        elif report.applied:
            self.plugin_held = target
            for entity_id in sent_ops:
                self.pending_in.pop(entity_id, None)
            if reconciling:
                self.need_full = self.force = False
                log.info("world reconciled with the server")

        for op in report.changes:
            self.outbox.pop(op[1], None)
            self.outbox[op[1]] = op
        await self.send_changes(ws)

        if not report.more:
            if self.requested is not None and not self.need_full:
                await ws.send(common.dumps({"t": "lock", "layer": self.requested}))
            if self.releasing:
                await ws.send(common.dumps({"t": "release"}))
                self.held, self.releasing = "", False
            if self.leaving and not self.unacked:
                await self.finish(ws)
            if self.resyncing and not self.unacked:
                self.resyncing, self.force = False, True
                raise Reconnect(full=True)
        self.take_commands(report)

        if not self.world_ok():
            self.say(f"open the world '{self.project_world}' to work on this project")
        elif not self.blocked:
            held = f", holding '{self.held}'" if self.held else ""
            phase = "syncing" if self.need_full else f"{len(self.members)}/10 users{held}"
            self.say(f"connected as {self.user} to session {self.session.session}: {phase}")

        if report.more or (report.applied and self.pending_in):
            return 0.05
        if self.requested is not None:
            return 0.2  # the user is waiting for the layer
        # never spend more than about a tenth of the time inside the editor
        return min(MAX_TICK_SECONDS, max(self.tick_seconds, 10 * (time.monotonic() - started)))

    async def send_changes(self, ws) -> None:
        if not self.outbox:
            return
        ops = list(self.outbox.values())
        self.outbox.clear()
        for batch in batches(ops):
            self.rid += 1
            self.unacked[self.rid] = batch
            await ws.send(common.dumps({"t": "changes", "rid": self.rid, "ops": batch}))

    async def finish(self, ws) -> None:
        await ws.send(common.dumps({"t": "release"}))
        await ws.close()
        self.session_path.unlink(missing_ok=True)
        await self.plugin(["STATUS\tleft the session", "END_SESSION"])
        raise Stop

    # ---------------------------------------------------------- server

    def on_message(self, message: dict) -> None:
        kind = message.get("t")
        if kind == "sync":
            for op in message["ops"]:
                self.pending_in.pop(op[1], None)
                self.pending_in[op[1]] = op
            self.seq = message.get("seq", self.seq)
        elif kind == "synced":
            self.synced = True
            self.seq = message.get("seq", self.seq)
        elif kind == "locks":
            self.locks, self.members = message["locks"], message["members"]
            self.layers = message.get("layers", self.layers)
            if self.held and self.locks.get(self.held) != self.user and self.requested is None:
                log.warning("lost the lock on '%s'", self.held)
                self.held = ""
        elif kind == "lock_result":
            if message["ok"]:
                self.held = message["layer"]
                log.info("locked '%s'", self.held)
            else:
                log.warning("'%s' is locked by %s", message["layer"], message.get("holder") or "?")
                if self.held == message["layer"]:
                    self.held = ""
            # a repeated answer must not cancel the request that followed it
            if message["layer"] == self.requested:
                self.requested = None
            if message["layer"] == self.wanted:
                self.wanted = None
            self.next_request()
        elif kind == "ack":
            self.unacked.pop(message.get("rid"), None)
        elif kind == "error":
            log.error("server: %s", message.get("msg"))

    async def receive(self, ws) -> dict:
        return _parse(await ws.recv())

    async def handshake(self, ws, session: SessionConfig) -> None:
        ssl_object = ws.transport.get_extra_info("ssl_object")
        certificate = ssl_object.getpeercert(binary_form=True)
        digest = common.fingerprint(certificate)
        expected = session.fingerprint or self.local_fingerprint(session.server)
        if expected and digest != expected:
            self.say("server certificate does not match the expected fingerprint, not connecting")
            await ws.close()
            raise Reconnect(delay=30)

        challenge = await self.receive(ws)
        public = common.public_raw(self.key.public_key())
        payload = common.auth_payload(bytes.fromhex(digest), common.unb64(challenge["nonce"]), public)
        await ws.send(common.dumps({"t": "auth", "key": common.b64(public),
                                    "sig": common.b64(self.key.sign(payload))}))
        welcome = await self.receive(ws)
        if welcome.get("t") != "welcome":
            self.say("the server does not know your key: send your public key to the administrator")
            raise Reconnect(delay=15)
        self.user = welcome["user"]

    @staticmethod
    def local_fingerprint(server: str) -> str:
        """For a server on this machine the fingerprint is picked up automatically."""
        host = server.split("://")[-1].split("/")[0].rsplit(":", 1)[0]
        if host not in ("127.0.0.1", "localhost", "[::1]"):
            return ""
        try:
            return (common.home_dir() / "local-server.fingerprint").read_text().strip()
        except OSError:
            return ""

    def tls(self, session: SessionConfig) -> ssl.SSLContext:
        context = ssl.create_default_context()
        if session.fingerprint or self.local_fingerprint(session.server):
            # pinned: the fingerprint is checked right after the handshake,
            # before anything is sent
            context.check_hostname = False
            context.verify_mode = ssl.CERT_NONE
        context.minimum_version = ssl.TLSVersion.TLSv1_3
        return context

    async def open(self, ws, session: SessionConfig) -> dict:
        await ws.send(common.dumps({
            "t": "open", "session": session.session, "create": session.create,
            "overwrite": session.overwrite and not self.overwrite_done, "world": self.world,
            "epoch": self.epoch, "seq": 0 if self.need_full else self.seq,
        }))
        opened = await self.receive(ws)
        if opened.get("t") != "opened":
            self.say(f"server refused: {opened.get('msg', 'unknown error')}")
            # retrying cannot help with a wrong ID, and must not overwrite later on by surprise
            if opened.get("code") in ("no_session", "slow_down", "busy"):
                self.drop_session()
            raise Reconnect(delay=10)
        self.remember(opened["session"])
        self.overwrite_done = True
        self.owner, self.project_world = opened["owner"], opened["world"]
        self.locks = opened["locks"]
        self.layers = opened.get("layers", [])
        if opened["full"]:
            # the server state wins over anything we had not delivered yet
            self.need_full = True
            self.pending_in.clear()
            self.outbox.clear()
            self.unacked.clear()
        self.epoch = opened["epoch"]

        mine = next((l for l, u in self.locks.items() if u == self.user), "")
        lost = self.held if self.held and not mine and self.held not in self.locks else ""
        self.held = mine
        if lost and not opened["full"]:
            # the lock expired while we were away and nobody took it: get it
            # back before sending the edits made in the meantime
            self.held = self.requested = lost
            await ws.send(common.dumps({"t": "lock", "layer": lost}))
            while self.requested == lost:  # a newer choice is sent by the next tick
                self.on_message(await self.receive(ws))
        return opened

    def drop_session(self) -> None:
        self.session_path.unlink(missing_ok=True)
        self.session = None

    def remember(self, session_id: str) -> None:
        """Keeps the ID the server gave, so that reconnecting or 'Rejoin' returns
        to this session instead of creating another one."""
        config = replace(self.session, session=session_id, create=False)
        text = f"server={config.server}\nsession={session_id}\nfingerprint={config.fingerprint}\n"
        (self.session_path.parent / "last-session.txt").write_text(text, encoding="utf-8")
        if (self.session.session, self.session.create) == (session_id, False):
            return
        log.info("session ID: %s", session_id)
        try:
            untouched = self.session_path.stat().st_mtime_ns == self.session_stamp
        except FileNotFoundError:
            untouched = False
        if untouched:  # else the user just asked for something else: keep that
            self.session_path.write_text(text, encoding="utf-8")
            self.session_stamp = self.session_path.stat().st_mtime_ns
        self.session = config

    async def seed(self, ws) -> None:
        """First user of a project: upload every layer of the open world."""
        changes: list = []
        layers: list = []
        while True:
            report = await self.plugin(self.header() + ["SEED"])
            self.check_instance(report)
            changes += [op for op in report.changes if op[0] == "p"]
            layers += report.layers
            if report.applied:
                break
            if not report.more:
                self.say("open your world in the World Editor to upload it")
                await asyncio.sleep(3)
        chunks = list(batches(changes)) or [[]]
        for index, chunk in enumerate(chunks):
            await ws.send(common.dumps({
                "t": "seed", "layers": layers if index == 0 else [], "world": self.world,
                "entities": [op[1:] for op in chunk], "done": index == len(chunks) - 1,
            }))
        self.project_world = self.world
        self.layers = layers
        self.need_full = False
        log.info("uploaded %d objects in %d layers", len(changes), len(layers))

    # ---------------------------------------------------------- session

    async def run_session(self) -> None:
        session = self.session
        self._reset_connection_state()
        async with connect(session.server, ssl=self.tls(session), max_size=common.MAX_MESSAGE_BYTES,
                           open_timeout=15, ping_interval=20, ping_timeout=30) as ws:
            await self.handshake(ws, session)
            report = await self.plugin(self.header())
            self.check_instance(report)
            opened = await self.open(ws, session)
            if not opened["seeded"]:
                await self.seed(ws)

            inbox: asyncio.Queue = asyncio.Queue()

            async def reader() -> None:
                try:
                    async for raw in ws:
                        inbox.put_nowait(_parse(raw))
                finally:
                    inbox.put_nowait(None)

            task = asyncio.ensure_future(reader())
            try:
                for rid in sorted(self.unacked):
                    await ws.send(common.dumps({"t": "changes", "rid": rid, "ops": self.unacked[rid]}))
                while True:
                    while not inbox.empty():
                        message = inbox.get_nowait()
                        if message is None:
                            raise Reconnect(delay=3)
                        self.on_message(message)
                    if self.session_changed():
                        await ws.send(common.dumps({"t": "release"}))
                        raise Reconnect(full=True)
                    try:
                        delay = await self.tick(ws)
                    except (WorkbenchError, OSError) as error:
                        self.say(f"Workbench is not answering ({error})")
                        delay = 3.0
                    await asyncio.sleep(delay)
            finally:
                task.cancel()

    def session_changed(self) -> bool:
        try:
            stamp = self.session_path.stat().st_mtime_ns
        except FileNotFoundError:
            return False
        if stamp == self.session_stamp:
            return False
        session = read_session(self.session_path)
        if session is None:
            return False
        first, self.session_stamp = self.session_stamp == 0, stamp
        if session != self.session:
            if self.session and (session.session, session.server) != (self.session.session, self.session.server):
                self.held = self.epoch = ""
                self.outbox.clear()
                self.unacked.clear()
            self.session = session
            self.overwrite_done = False
            return not first
        return False

    async def run(self) -> None:
        failures = 0
        while True:
            self.session_changed()
            if self.session is None:
                try:
                    await self.plugin(self.header())  # also notices that Workbench closed
                except Stop:
                    return
                except (OSError, WorkbenchError):
                    pass
                await asyncio.sleep(2)
                continue
            try:
                await self.run_session()
                delay = 3.0
            except Stop:
                return
            except Reconnect as again:
                if again.full:
                    self.need_full = True
                    self.seq = 0
                delay = again.delay
                failures = 0
            except (OSError, ConnectionClosed, InvalidHandshake, InvalidURI, TimeoutError,
                    asyncio.TimeoutError, WorkbenchError, ValueError, KeyError) as error:
                failures += 1
                delay = min(30.0, 2.0 * failures)
                self.say(f"offline ({type(error).__name__}: {error}), retrying")
            try:
                await self.plugin(self.header())  # only to show the status
            except Stop:
                return
            except (OSError, WorkbenchError):
                pass
            await asyncio.sleep(delay)


def _parse(raw) -> dict:
    import json
    message = json.loads(raw)
    if not isinstance(message, dict):
        raise ValueError("unexpected message")
    return message


def single_instance() -> socket.socket | None:
    lock = socket.socket()
    try:
        lock.bind(("127.0.0.1", INSTANCE_PORT))
    except OSError:
        return None
    lock.listen(1)
    return lock


async def bridge(port: int) -> None:
    workbench = Workbench(port=port)
    deadline = time.monotonic() + WORKBENCH_GONE_SECONDS
    while True:
        try:
            directory = await asyncio.to_thread(workbench.hello)
            break
        except (OSError, WorkbenchError) as error:
            if time.monotonic() > deadline:
                log.error("cannot reach Workbench: %s", error)
                return
            await asyncio.sleep(2)
    handler = logging.FileHandler(directory / "client.log", mode="w", encoding="utf-8")
    handler.setFormatter(logging.Formatter("%(asctime)s %(levelname)s %(message)s"))
    logging.getLogger("ckcollab").addHandler(handler)
    client = Client(workbench, directory / "session.txt")
    public = common.public_openssh(client.key.public_key())
    (directory / "pubkey.txt").write_text(public + "\n", encoding="utf-8")
    log.info("public key: %s", public)
    await client.run()


def main(argv: list[str] | None = None) -> None:
    argv = sys.argv[1:] if argv is None else argv
    parser = argparse.ArgumentParser(prog="collab_client", description="CK Collaborative Mapping client")
    parser.add_argument("command", nargs="?", default="run", choices=["run", "keygen"])
    parser.add_argument("--netapi-port", type=int,
                        default=int(os.environ.get("CKCOLLAB_NETAPI_PORT", NETAPI_PORT)))
    args = parser.parse_args(argv)
    logging.basicConfig(level=logging.INFO, format="%(asctime)s %(levelname)s %(message)s")
    logging.getLogger("websockets").setLevel(logging.WARNING)

    if args.command == "keygen":
        key = common.load_or_create_key(common.home_dir() / "id_ed25519")
        print(common.public_openssh(key.public_key()))
        return
    lock = single_instance()
    if lock is None:
        log.info("the client is already running")
        return
    try:
        asyncio.run(bridge(args.netapi_port))
    except KeyboardInterrupt:
        pass
    finally:
        lock.close()
