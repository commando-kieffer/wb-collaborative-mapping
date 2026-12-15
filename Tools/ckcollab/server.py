"""Central authority: authentication, layer locks and entity state.

One asyncio process. State is a map per project (entity id -> layer, record,
modification number). Records are opaque strings produced by the Workbench
plugin, so the server never needs to understand Enfusion.
"""

from __future__ import annotations

import argparse
import asyncio
import datetime
import gzip
import ipaddress
import json
import logging
import logging.handlers
import os
import secrets
import ssl
import sys
from collections import deque
from dataclasses import dataclass, field
from pathlib import Path

from cryptography import x509
from cryptography.exceptions import InvalidSignature
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import ec
from cryptography.x509.oid import NameOID
from websockets.asyncio.server import ServerConnection, serve
from websockets.exceptions import ConnectionClosed

from . import common

log = logging.getLogger("ckcollab.server")

MAX_PROJECTS = 5
MAX_USERS = 10
LOCK_GRACE_SECONDS = 90.0
SAVE_DELAY_SECONDS = 3.0
AUTH_TIMEOUT_SECONDS = 10.0
MAX_ENTITIES = 500_000
MAX_RECORD_CHARS = 1_000_000
# guessing session IDs: wrong tries allowed per user and per window
MAX_WRONG_IDS = 10
WRONG_ID_WINDOW_SECONDS = 600.0


# ---------------------------------------------------------------- users

class UserStore:
    """authorized_keys: 'ssh-ed25519 AAAA... name [admin]', one per line."""

    def __init__(self, path: Path):
        self.path = path
        self._mtime: float | None = None
        self._users: dict[bytes, tuple[str, bool]] = {}

    def users(self) -> dict[bytes, tuple[str, bool]]:
        try:
            mtime = self.path.stat().st_mtime_ns
        except FileNotFoundError:
            self._users, self._mtime = {}, None
            return self._users
        if mtime != self._mtime:
            users: dict[bytes, tuple[str, bool]] = {}
            for number, line in enumerate(self.path.read_text(encoding="utf-8").splitlines(), 1):
                line = line.strip()
                if not line or line.startswith("#"):
                    continue
                parts = line.split()
                try:
                    key = common.parse_public_openssh(line)
                    users[common.public_raw(key)] = (parts[2], "admin" in parts[3:])
                except (ValueError, IndexError) as error:
                    log.warning("authorized_keys line %d ignored: %s", number, error)
            self._users, self._mtime = users, mtime
        return self._users

    def add(self, name: str, public_key: str, admin: bool) -> None:
        if not common.USER_NAME_RE.match(name):
            raise ValueError("user names are 1-32 characters: letters, digits, _ . -")
        key = common.parse_public_openssh(public_key)
        if any(n == name for n, _ in self.users().values()):
            raise ValueError(f"user {name!r} already exists")
        if common.public_raw(key) in self.users():
            raise ValueError("this key is already registered")
        self.path.parent.mkdir(parents=True, exist_ok=True)
        with self.path.open("a", encoding="utf-8") as handle:
            handle.write(f"{common.public_openssh(key)} {name}{' admin' if admin else ''}\n")
        self._mtime = None

    def remove(self, name: str) -> bool:
        if not self.path.exists():
            return False
        lines = self.path.read_text(encoding="utf-8").splitlines()
        kept = [l for l in lines if not (len(l.split()) > 2 and l.split()[2] == name)]
        if len(kept) == len(lines):
            return False
        self.path.write_text("".join(l + "\n" for l in kept), encoding="utf-8")
        self._mtime = None
        return True


# ---------------------------------------------------------------- projects

@dataclass(eq=False)
class Member:
    ws: ServerConnection
    user: str
    admin: bool
    key: bytes
    dirty: dict = field(default_factory=dict)      # entity ids to (re)send, ordered
    control: deque = field(default_factory=deque)  # messages sent after the data
    wake: asyncio.Event = field(default_factory=asyncio.Event)
    writer: asyncio.Task | None = None

    def send(self, message: dict) -> None:
        self.control.append(message)
        self.wake.set()


class Project:
    def __init__(self, session_id: str, owner: str, world: str):
        self.id = session_id                    # what people type to join
        self.owner = owner
        self.world = world
        self.epoch = secrets.token_hex(8)
        self.seq = 0
        self.seeded = False
        self.layers: dict[str, None] = {}
        self.entities: dict[str, list] = {}     # id -> [layer, record, modseq, author]
        self.tombstones: dict[str, list] = {}   # id -> [layer, modseq, author]
        # live only
        self.members: dict[str, Member] = {}
        self.locks: dict[str, str] = {}         # layer -> user
        self.grace: dict[str, asyncio.TimerHandle] = {}
        self.unload_timer: asyncio.TimerHandle | None = None

    # persistence
    def snapshot(self) -> dict:
        return {
            "id": self.id, "owner": self.owner, "world": self.world, "epoch": self.epoch,
            "seq": self.seq, "seeded": self.seeded, "layers": list(self.layers),
            "entities": {k: list(v) for k, v in self.entities.items()},
            "tombstones": dict(self.tombstones),
        }

    @classmethod
    def restore(cls, data: dict) -> "Project":
        project = cls(data["id"], data["owner"], data["world"])
        project.epoch = data["epoch"]
        project.seq = data["seq"]
        project.seeded = data["seeded"]
        project.layers = dict.fromkeys(data["layers"])
        project.entities = data["entities"]
        project.tombstones = data["tombstones"]
        return project

    # state changes
    def put(self, entity_id: str, layer: str, record: str, author: str) -> None:
        self.seq += 1
        self.entities[entity_id] = [layer, record, self.seq, author]
        self.tombstones.pop(entity_id, None)
        self.layers.setdefault(layer)

    def delete(self, entity_id: str, author: str) -> None:
        entry = self.entities.pop(entity_id, None)
        if entry:
            self.seq += 1
            self.tombstones[entity_id] = [entry[0], self.seq, author]

    def changed_since(self, since: int, user: str) -> list[str]:
        """Ids to resend to a returning client. Its own edits are skipped: it
        has them already, possibly in a newer state than ours."""
        changed = [(v[2], i) for i, v in self.entities.items() if v[2] > since and v[3] != user]
        changed += [(v[1], i) for i, v in self.tombstones.items() if v[1] > since and v[2] != user]
        return [i for _, i in sorted(changed)]

    def op_for(self, entity_id: str) -> list:
        entry = self.entities.get(entity_id)
        if entry:
            return ["p", entity_id, entry[0], entry[1]]
        return ["d", entity_id]

    def lock_holder(self, layer: str, ignore_user: str | None = None) -> tuple[str, str] | None:
        for locked, user in self.locks.items():
            if user != ignore_user and common.layers_overlap(locked, layer):
                return locked, user
        return None

    def layer_of(self, user: str) -> str | None:
        return next((layer for layer, u in self.locks.items() if u == user), None)


class Hub:
    def __init__(self, data_dir: Path, lock_grace: float = LOCK_GRACE_SECONDS):
        self.data_dir = data_dir
        self.projects_dir = data_dir / "projects"
        self.projects_dir.mkdir(parents=True, exist_ok=True)
        self.users = UserStore(data_dir / "authorized_keys")
        self.live: dict[str, Project] = {}
        self.lock_grace = lock_grace
        self.cert_sha256 = b""
        self._save_timers: dict[str, asyncio.TimerHandle] = {}
        self._save_tasks: set[asyncio.Task] = set()
        self._save_lock = asyncio.Lock()
        self._wrong_ids: dict[str, deque] = {}

    # ---- persistence

    def _path(self, session_id: str) -> Path:
        return self.projects_dir / (session_id + ".json.gz")

    def _write(self, path: Path, data: dict) -> None:
        temp = path.with_suffix(".tmp")
        with gzip.open(temp, "wt", encoding="utf-8", compresslevel=5) as handle:
            json.dump(data, handle, separators=(",", ":"), ensure_ascii=False)
        os.replace(temp, path)

    async def _save(self, project: Project) -> None:
        if not project.seeded:
            return
        async with self._save_lock:
            await asyncio.to_thread(self._write, self._path(project.id), project.snapshot())

    def save_later(self, project: Project) -> None:
        if project.id in self._save_timers:
            return

        def fire() -> None:
            self._save_timers.pop(project.id, None)
            task = asyncio.ensure_future(self._save(project))
            self._save_tasks.add(task)
            task.add_done_callback(self._save_tasks.discard)

        loop = asyncio.get_running_loop()
        self._save_timers[project.id] = loop.call_later(SAVE_DELAY_SECONDS, fire)

    def save_now(self, project: Project) -> None:
        timer = self._save_timers.pop(project.id, None)
        if timer:
            timer.cancel()
        if project.seeded:
            self._write(self._path(project.id), project.snapshot())

    def flush_all(self) -> None:
        for project in self.live.values():
            self.save_now(project)

    def load(self, session_id: str) -> Project | None:
        path = self._path(session_id)
        if not path.exists():
            return None
        with gzip.open(path, "rt", encoding="utf-8") as handle:
            return Project.restore(json.load(handle))

    # ---- live sessions

    def unload(self, project: Project) -> None:
        if project.members:
            return
        for timer in project.grace.values():
            timer.cancel()
        if project.unload_timer:
            project.unload_timer.cancel()
        self.save_now(project)
        self.live.pop(project.id, None)
        log.info("session %s closed", project.id)

    def make_room(self) -> bool:
        if len(self.live) < MAX_PROJECTS:
            return True
        for project in list(self.live.values()):
            if not project.members:
                self.unload(project)
                return True
        return False

    # ---- session IDs

    def new_id(self) -> str:
        while True:
            session_id = common.new_session_id()
            if session_id not in self.live and not self._path(session_id).exists():
                return session_id

    def guessing(self, user: str) -> bool:
        tries = self._wrong_ids.setdefault(user, deque())
        now = asyncio.get_running_loop().time()
        while tries and now - tries[0] > WRONG_ID_WINDOW_SECONDS:
            tries.popleft()
        return len(tries) >= MAX_WRONG_IDS

    # ---- broadcasting

    def state_message(self, project: Project) -> dict:
        return {"t": "locks", "locks": dict(project.locks), "members": sorted(project.members),
                "layers": list(project.layers)}

    def broadcast_state(self, project: Project) -> None:
        message = self.state_message(project)
        for member in project.members.values():
            member.send(message)

    def mark(self, project: Project, entity_ids: list[str], skip: Member | None) -> None:
        for member in project.members.values():
            if member is skip:
                continue
            for entity_id in entity_ids:
                member.dirty.pop(entity_id, None)
                member.dirty[entity_id] = None
            member.wake.set()

    async def writer(self, project: Project, member: Member) -> None:
        """Single sender per member. Data always goes out before control
        messages, so a lock grant never overtakes the changes it depends on.
        Because only ids are queued, repeated edits coalesce into one."""
        try:
            while True:
                await member.wake.wait()
                member.wake.clear()
                while member.dirty or member.control:
                    if member.dirty:
                        ops, size = [], 0
                        while member.dirty and len(ops) < common.BATCH_ENTITIES and size < common.BATCH_BYTES:
                            entity_id = next(iter(member.dirty))
                            del member.dirty[entity_id]
                            op = project.op_for(entity_id)
                            size += len(op[-1]) + 64
                            ops.append(op)
                        batch = {"t": "sync", "ops": ops}
                        if not member.dirty:
                            batch["seq"] = project.seq  # safe resume point for this client
                        await member.ws.send(common.dumps(batch))
                        continue
                    message = member.control.popleft()
                    if message.get("t") == "synced":
                        message["seq"] = project.seq
                    await member.ws.send(common.dumps(message))
        except ConnectionClosed:
            pass

    # ---- locks

    def release_user(self, project: Project, user: str) -> None:
        timer = project.grace.pop(user, None)
        if timer:
            timer.cancel()
        for layer in [l for l, u in project.locks.items() if u == user]:
            del project.locks[layer]

    def expire_lock(self, project: Project, user: str) -> None:
        project.grace.pop(user, None)
        if user not in project.members:
            self.release_user(project, user)
            self.broadcast_state(project)

    # ---- connection

    async def authenticate(self, ws: ServerConnection) -> tuple[str, bool, bytes] | None:
        nonce = secrets.token_bytes(32)
        await ws.send(common.dumps({"t": "challenge", "nonce": common.b64(nonce), "v": common.PROTOCOL_VERSION}))
        try:
            raw = await asyncio.wait_for(ws.recv(), AUTH_TIMEOUT_SECONDS)
            if len(raw) > common.MAX_PREAUTH_BYTES:
                return None
            message = json.loads(raw)
            public = common.unb64(message["key"])
            signature = common.unb64(message["sig"])
            entry = self.users.users().get(public)
            if message.get("t") != "auth" or entry is None:
                return None
            key = common.parse_public_openssh("ssh-ed25519 " + _ssh_blob(public))
            key.verify(signature, common.auth_payload(self.cert_sha256, nonce, public))
        except (asyncio.TimeoutError, ValueError, KeyError, TypeError, InvalidSignature):
            return None
        return entry[0], entry[1], public

    async def handle(self, ws: ServerConnection) -> None:
        peer = ws.remote_address[0] if ws.remote_address else "?"
        try:
            identity = await self.authenticate(ws)
            if identity is None:
                log.warning("authentication failed from %s", peer)
                await ws.send(common.dumps({"t": "error", "code": "auth",
                                            "msg": "unknown key or bad signature"}))
                await ws.close(1008, "auth")
                return
            user, admin, key = identity
            ws.protocol.max_message_size = common.MAX_MESSAGE_BYTES
            await ws.send(common.dumps({"t": "welcome", "user": user, "admin": admin}))
            log.info("%s connected from %s", user, peer)
            await self.session(ws, user, admin, key)
        except ConnectionClosed:
            pass

    async def fail(self, ws: ServerConnection, code: str, text: str) -> None:
        await ws.send(common.dumps({"t": "error", "code": code, "msg": text}))

    async def session(self, ws: ServerConnection, user: str, admin: bool, key: bytes) -> None:
        member = Member(ws, user, admin, key)
        project: Project | None = None
        try:
            async for raw in ws:
                if self.users.users().get(key, (None,))[0] != user:
                    await ws.close(1008, "access revoked")
                    break
                try:
                    message = json.loads(raw)
                    kind = message["t"]
                    if project is None:
                        if kind == "open":
                            project = await self.open(member, message)
                        else:
                            await self.fail(ws, "protocol", "open a session first")
                    elif project.members.get(user) is not member:
                        break  # replaced by a newer connection of the same user
                    else:
                        self.dispatch(project, member, kind, message)
                except (ValueError, KeyError, TypeError) as error:
                    log.warning("bad message from %s: %r", user, error)
                    await self.fail(ws, "protocol", "bad message")
        finally:
            if project is not None:
                self.leave(project, member)

    async def open(self, member: Member, message: dict) -> Project | None:
        typed = str(message.get("session", "")).strip()
        create = bool(message.get("create"))
        world = str(message.get("world", ""))[:260]
        full_server = f"the server already runs {MAX_PROJECTS} sessions"

        if typed:
            if self.guessing(member.user):
                await self.fail(member.ws, "slow_down", "too many wrong session IDs, try again in a few minutes")
                return None
            session_id = common.parse_session_id(typed)
            project = (self.live.get(session_id) or self.load(session_id)) if session_id else None
            if project is None:
                self._wrong_ids[member.user].append(asyncio.get_running_loop().time())
                log.warning("%s: unknown session ID", member.user)
                await self.fail(member.ws, "no_session", f"there is no session {typed[:12]!r}")
                return None
            if project.id not in self.live and not self.make_room():
                await self.fail(member.ws, "capacity", full_server)
                return None
        else:
            if not create:
                await self.fail(member.ws, "no_session", "no session ID given")
                return None
            if not self.make_room():
                await self.fail(member.ws, "capacity", full_server)
                return None
            project = Project(self.new_id(), member.user, world)
        self.live[project.id] = project

        if member.user not in project.members and len(project.members) >= MAX_USERS:
            await self.fail(member.ws, "full", f"the session already has {MAX_USERS} users")
            return None

        owner = member.user == project.owner
        if message.get("overwrite") and (owner or member.admin) and project.seeded:
            if set(project.members) - {member.user}:
                await self.fail(member.ws, "busy", "others are connected; the server copy cannot be replaced now")
                return None
            fresh = Project(project.id, member.user, world)
            self.live[project.id] = fresh
            project = fresh
            owner = True

        if not project.seeded and not owner:
            await self.fail(member.ws, "not_ready", f"{project.owner} has not uploaded the world yet")
            self.unload(project)
            return None

        previous = project.members.get(member.user)
        if previous:
            if previous.writer:
                previous.writer.cancel()
            await previous.ws.close(1000, "replaced by a new connection")

        if project.unload_timer:
            project.unload_timer.cancel()
            project.unload_timer = None
        timer = project.grace.pop(member.user, None)
        if timer:
            timer.cancel()

        since = int(message.get("seq") or 0)
        full = message.get("epoch") != project.epoch or since <= 0 or since > project.seq
        if not project.seeded:
            # the (re)uploader starts from an empty server state
            project.entities.clear()
            project.tombstones.clear()
            project.world = world or project.world

        await member.ws.send(common.dumps({
            "t": "opened", "session": project.id, "owner": project.owner, "world": project.world,
            "epoch": project.epoch, "seeded": project.seeded, "full": full,
            "layers": list(project.layers), "locks": dict(project.locks),
        }))

        project.members[member.user] = member
        if project.seeded:
            if full:
                member.dirty = dict.fromkeys(project.entities)
            else:
                member.dirty = dict.fromkeys(project.changed_since(since, member.user))
            member.control.append({"t": "synced", "full": full})
        member.writer = asyncio.ensure_future(self.writer(project, member))
        member.wake.set()
        self.broadcast_state(project)
        log.info("%s joined session %s (%d/%d)", member.user, project.id, len(project.members), MAX_USERS)
        return project

    def dispatch(self, project: Project, member: Member, kind: str, message: dict) -> None:
        user = member.user
        if kind == "seed":
            if user != project.owner or project.seeded:
                member.send({"t": "error", "code": "protocol", "msg": "not expecting a world upload"})
                return
            for layer in message.get("layers", []):
                project.layers.setdefault(str(layer)[:260])
            for entity_id, layer, record in message.get("entities", []):
                self.check_record(project, record)
                project.put(str(entity_id), str(layer), record, user)
            if message.get("done"):
                project.seeded = True
                project.world = str(message.get("world") or project.world)[:260]
                self.save_later(project)
                member.send({"t": "synced", "full": False, "seeded": True})
                log.info("session %s seeded: %d entities, %d layers", project.id,
                         len(project.entities), len(project.layers))

        elif kind == "changes":
            held = project.layer_of(user)
            accepted, rejected = [], []
            for op in message["ops"]:
                entity_id = str(op[1])
                current = project.entities.get(entity_id)
                if op[0] == "p":
                    layer, record = str(op[2]), op[3]
                    self.check_record(project, record)
                    allowed = (held is not None and common.covers(held, layer)
                               and (current is None or common.covers(held, current[0])))
                    if allowed:
                        project.put(entity_id, layer, record, user)
                        accepted.append(entity_id)
                    else:
                        rejected.append(entity_id)
                elif op[0] == "d":
                    if current is None:
                        continue
                    if held is not None and common.covers(held, current[0]):
                        project.delete(entity_id, user)
                        accepted.append(entity_id)
                    else:
                        rejected.append(entity_id)
            if accepted:
                self.mark(project, accepted, skip=member)
                self.save_later(project)
            if rejected:
                # the server is the authority: push its version back to the sender
                for entity_id in rejected:
                    member.dirty[entity_id] = None
                log.warning("%s: %d change(s) outside the locked layer rejected", user, len(rejected))
            member.send({"t": "ack", "rid": message.get("rid"), "rejected": len(rejected)})

        elif kind == "lock":
            layer = str(message["layer"])[:260]
            if not layer or not project.seeded:
                member.send({"t": "lock_result", "ok": False, "layer": layer, "holder": ""})
                return
            holder = project.lock_holder(layer, ignore_user=user)
            if holder:
                member.send({"t": "lock_result", "ok": False, "layer": layer, "holder": holder[1]})
                return
            self.release_user(project, user)  # one lock per user
            project.locks[layer] = user
            project.layers.setdefault(layer)
            self.save_later(project)
            self.broadcast_state(project)
            member.send({"t": "lock_result", "ok": True, "layer": layer, "holder": user})

        elif kind == "release":
            self.release_user(project, user)
            self.broadcast_state(project)

        else:
            member.send({"t": "error", "code": "protocol", "msg": "unknown message"})

    def check_record(self, project: Project, record: str) -> None:
        if not isinstance(record, str) or len(record) > MAX_RECORD_CHARS:
            raise ValueError("record too large")
        if len(project.entities) >= MAX_ENTITIES:
            raise ValueError("project has too many entities")

    def leave(self, project: Project, member: Member) -> None:
        if member.writer:
            member.writer.cancel()
        if project.members.get(member.user) is not member:
            return
        del project.members[member.user]
        loop = asyncio.get_running_loop()
        if project.layer_of(member.user) is not None:
            # keep the lock for a moment: a network blip must not lose it
            project.grace[member.user] = loop.call_later(self.lock_grace, self.expire_lock, project, member.user)
        self.broadcast_state(project)
        log.info("%s left session %s", member.user, project.id)
        if not project.members:
            self.save_now(project)
            project.unload_timer = loop.call_later(self.lock_grace, self.unload, project)


def _ssh_blob(public_raw: bytes) -> str:
    name = b"ssh-ed25519"
    blob = len(name).to_bytes(4, "big") + name + len(public_raw).to_bytes(4, "big") + public_raw
    return common.b64(blob)


# ---------------------------------------------------------------- TLS

def ensure_certificate(data_dir: Path, names: list[str]) -> tuple[Path, Path]:
    """Self-signed P-256 certificate, created once. Clients pin its fingerprint."""
    cert_path, key_path = data_dir / "server.crt", data_dir / "server.key"
    if cert_path.exists() and key_path.exists():
        return cert_path, key_path
    key = ec.generate_private_key(ec.SECP256R1())
    subject = x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, "ckcollab")])
    alt: list[x509.GeneralName] = []
    for name in dict.fromkeys(["localhost", "127.0.0.1", *names]):
        try:
            alt.append(x509.IPAddress(ipaddress.ip_address(name)))
        except ValueError:
            alt.append(x509.DNSName(name))
    now = datetime.datetime.now(datetime.timezone.utc)
    cert = (x509.CertificateBuilder()
            .subject_name(subject).issuer_name(subject)
            .public_key(key.public_key())
            .serial_number(x509.random_serial_number())
            .not_valid_before(now - datetime.timedelta(days=1))
            .not_valid_after(now + datetime.timedelta(days=3650))
            .add_extension(x509.SubjectAlternativeName(alt), critical=False)
            .sign(key, hashes.SHA256()))
    common.write_private(key_path, key.private_bytes(
        serialization.Encoding.PEM, serialization.PrivateFormat.PKCS8, serialization.NoEncryption()))
    cert_path.write_bytes(cert.public_bytes(serialization.Encoding.PEM))
    return cert_path, key_path


def certificate_fingerprint(cert_path: Path) -> str:
    """SHA-256 of the leaf (first) certificate in a PEM file."""
    cert = x509.load_pem_x509_certificate(cert_path.read_bytes())
    return common.fingerprint(cert.public_bytes(serialization.Encoding.DER))


def tls_context(cert: Path, key: Path) -> ssl.SSLContext:
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    context.minimum_version = ssl.TLSVersion.TLSv1_3
    context.load_cert_chain(cert, key)
    return context


async def start(hub: Hub, host: str, port: int, cert: Path, key: Path):
    hub.cert_sha256 = bytes.fromhex(certificate_fingerprint(cert))
    return await serve(hub.handle, host, port, ssl=tls_context(cert, key),
                       max_size=common.MAX_PREAUTH_BYTES, max_queue=8,
                       ping_interval=20, ping_timeout=30, server_header=None)


# ---------------------------------------------------------------- command line

async def run(args: argparse.Namespace) -> None:
    data = Path(args.data)
    hub = Hub(data)
    if args.cert:
        cert, key = Path(args.cert), Path(args.key)
    else:
        cert, key = ensure_certificate(data, args.san)
    server = await start(hub, args.host, args.port, cert, key)
    fp = certificate_fingerprint(cert)
    (common.home_dir()).mkdir(parents=True, exist_ok=True)
    (common.home_dir() / "local-server.fingerprint").write_text(fp + "\n", encoding="ascii")
    log.info("listening on wss://%s:%d (TLS 1.3 only)", args.host, args.port)
    log.info("certificate fingerprint: %s", fp)
    if not hub.users.users():
        log.warning("no users yet: add one with 'add-user <name> \"ssh-ed25519 AAAA...\"'")
    stop = asyncio.Event()
    loop = asyncio.get_running_loop()
    try:
        import signal
        for name in (signal.SIGINT, signal.SIGTERM):
            loop.add_signal_handler(name, stop.set)
    except (NotImplementedError, AttributeError):
        pass  # Windows: Ctrl+C raises KeyboardInterrupt instead
    try:
        await stop.wait()
    finally:
        hub.flush_all()
        server.close()


def main(argv: list[str] | None = None) -> None:
    argv = sys.argv[1:] if argv is None else argv
    parser = argparse.ArgumentParser(prog="collab_server", description="CK Collaborative Mapping server")
    parser.add_argument("--data", default=str(common.home_dir() / "server"), help="data directory")
    commands = parser.add_subparsers(dest="command")

    run_cmd = commands.add_parser("run", help="start the server (default)")
    run_cmd.add_argument("--host", default="127.0.0.1", help="0.0.0.0 to accept remote clients")
    run_cmd.add_argument("--port", type=int, default=common.DEFAULT_PORT)
    run_cmd.add_argument("--cert", help="PEM certificate chain (default: self-signed)")
    run_cmd.add_argument("--key", help="PEM private key for --cert")
    run_cmd.add_argument("--san", action="append", default=[], help="extra name/IP for the self-signed certificate")

    add = commands.add_parser("add-user", help="authorise a public key")
    add.add_argument("name")
    add.add_argument("public_key", help="'ssh-ed25519 AAAA...' (quote it)")
    add.add_argument("--admin", action="store_true")
    remove = commands.add_parser("remove-user")
    remove.add_argument("name")
    commands.add_parser("list-users")
    commands.add_parser("list-sessions", help="session IDs saved on this server")
    commands.add_parser("fingerprint")

    args = parser.parse_args(argv)
    logging.basicConfig(level=logging.INFO, format="%(asctime)s %(levelname)s %(message)s")
    data = Path(args.data)
    if args.command in (None, "run"):
        data.mkdir(parents=True, exist_ok=True)
        handler = logging.handlers.RotatingFileHandler(
            data / "server.log", maxBytes=2_000_000, backupCount=2, encoding="utf-8")
        handler.setFormatter(logging.Formatter("%(asctime)s %(levelname)s %(message)s"))
        logging.getLogger("ckcollab").addHandler(handler)
    store = UserStore(data / "authorized_keys")

    if args.command in (None, "run"):
        if args.command is None:
            args = parser.parse_args([*argv, "run"])
        if bool(args.cert) != bool(args.key):
            parser.error("--cert and --key go together")
        try:
            asyncio.run(run(args))
        except KeyboardInterrupt:
            pass
    elif args.command == "add-user":
        try:
            store.add(args.name, args.public_key, args.admin)
        except ValueError as error:
            parser.exit(1, f"error: {error}\n")
        print(f"added {args.name}")
    elif args.command == "remove-user":
        print("removed" if store.remove(args.name) else "no such user")
    elif args.command == "list-users":
        for name, admin in store.users().values():
            print(name + (" (admin)" if admin else ""))
    elif args.command == "list-sessions":
        hub = Hub(data)
        for path in sorted(hub.projects_dir.glob("*.json.gz"), key=lambda p: p.stat().st_mtime, reverse=True):
            project = hub.load(path.name.removesuffix(".json.gz"))
            changed = datetime.datetime.fromtimestamp(path.stat().st_mtime).strftime("%Y-%m-%d %H:%M")
            print(f"{project.id}  owner {project.owner}  {len(project.entities)} objects  "
                  f"changed {changed}  {project.world}")
    elif args.command == "fingerprint":
        cert = data / "server.crt"
        print(certificate_fingerprint(cert) if cert.exists() else "no certificate yet: run the server once")
