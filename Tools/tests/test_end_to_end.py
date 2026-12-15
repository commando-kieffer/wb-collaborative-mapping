"""Real server, real clients, real TLS; only Workbench is faked.

    python -m unittest discover -s tests -v      (from the Tools folder)
"""

from __future__ import annotations

import asyncio
import json
import os
import ssl
import sys
import tempfile
import time
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
sys.path.insert(0, str(Path(__file__).resolve().parent))

from websockets.asyncio.client import connect  # noqa: E402
from websockets.exceptions import ConnectionClosed  # noqa: E402

from ckcollab import common, server  # noqa: E402
from ckcollab.client import Client  # noqa: E402
from ckcollab.workbench import Workbench  # noqa: E402
from fake_workbench import FakeWorld  # noqa: E402


class Base(unittest.IsolatedAsyncioTestCase):
    async def asyncSetUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        os.environ["CKCOLLAB_HOME"] = str(self.root / "home")
        self.data = self.root / "server"
        self.data.mkdir()
        self.tasks: list[asyncio.Task] = []
        self.worlds: list[FakeWorld] = []
        self.port = 0
        await self.start_server()

    async def start_server(self):
        self.hub = server.Hub(self.data, lock_grace=1.0)
        cert, key = server.ensure_certificate(self.data, [])
        self.server = await server.start(self.hub, "127.0.0.1", self.port, cert, key)
        self.port = self.server.sockets[0].getsockname()[1]
        self.fingerprint = server.certificate_fingerprint(cert)
        (self.root / "home").mkdir(exist_ok=True)
        (self.root / "home" / "local-server.fingerprint").write_text(self.fingerprint)
        self.url = f"wss://127.0.0.1:{self.port}"

    async def stop_server(self):
        self.hub.flush_all()
        self.server.close()
        await self.server.wait_closed()

    async def asyncTearDown(self):
        for task in self.tasks:
            task.cancel()
        await asyncio.gather(*self.tasks, return_exceptions=True)
        await self.stop_server()
        for world in self.worlds:
            world.stop()
        self.tmp.cleanup()

    def new_key(self, name: str, register: bool = True, admin: bool = False):
        path = self.root / "keys" / name
        key = common.load_or_create_key(path)
        if register:
            self.hub.users.add(name, common.public_openssh(key.public_key()), admin)
        return path, key

    def mapper(self, name: str, session_id: str = "", world: FakeWorld | None = None):
        """Hosts a new session when no ID is given, as the plugin's menu does."""
        path, _ = self.new_key(name, not (self.root / "keys" / name).exists())
        if world is None:
            world = FakeWorld(self.root / "wb" / name)
        port = world.start()
        self.worlds.append(world)
        session = world.directory / "session.txt"
        session.write_text(f"server={self.url}\n" + (f"session={session_id}\n" if session_id else "create=1\n"))
        client = Client(Workbench(port=port, timeout=20), session, tick=0.05, key_path=path)
        self.tasks.append(asyncio.ensure_future(client.run()))
        return world, client

    async def until(self, condition, message: str, seconds: float = 15.0):
        end = time.monotonic() + seconds
        while time.monotonic() < end:
            if condition():
                return
            await asyncio.sleep(0.02)
        self.fail("timed out waiting for " + message)

    async def host(self, name: str, world: FakeWorld | None = None):
        """Returns once the world is uploaded, with the ID written for the others."""
        world, client = self.mapper(name, "", world)
        last = world.directory / "last-session.txt"
        await self.until(lambda: last.exists() and client.session.session in self.hub.live
                         and self.hub.live[client.session.session].seeded, "seed")
        self.sid = client.session.session
        return world, client

    @property
    def project(self) -> server.Project:
        return self.hub.live[self.sid]

    async def lock(self, world, client, layer):
        world.command("lock", layer)
        await self.until(lambda: world.held == layer, f"lock on {layer}")


class Collaboration(Base):
    async def two_mappers(self):
        a_world = FakeWorld(self.root / "wb" / "alice")
        for layer in ("roads", "houses", "trees"):
            a_world.add(layer, f"E\t{layer}\tprefab\t\nv\tcoords\t3\t1 2 3")
        alice, a = await self.host("alice", a_world)
        bob, b = self.mapper("bob", self.sid)
        await self.until(lambda: bob.content() == alice.content() and b.synced and not b.need_full, "join")
        return alice, a, bob, b

    async def test_lock_edit_sync(self):
        alice, a, bob, b = await self.two_mappers()
        await self.lock(alice, a, "roads")
        key = alice.add("roads", "E\tRoad\tprefab\tmain\nv\tcoords\t3\t5 0 5")
        await self.until(lambda: bob.content() == alice.content(), "create")
        alice.edit(key, "E\tRoad\tprefab\tmain\nv\tcoords\t3\t9 0 9")
        await self.until(lambda: bob.content() == alice.content(), "modify")
        alice.remove(key)
        await self.until(lambda: bob.content() == alice.content(), "delete")

        # bob cannot take alice's layer (nor a parent or child of it)
        bob.command("lock", "roads")
        bob.command("lock", "roads/bridges")
        await asyncio.sleep(0.6)
        self.assertEqual(bob.held, "")
        self.assertEqual(self.project.locks, {"roads": "alice"})

        await self.lock(bob, b, "houses")
        bob.add("houses", "E\tHouse\tprefab\t\n")
        bob.add("houses/farm", "E\tBarn\tprefab\t\n")
        await self.until(lambda: alice.content() == bob.content(), "bob's houses")

        # one lock per user: taking another layer releases the previous one
        await self.lock(bob, b, "trees")
        await self.until(lambda: self.project.locks == {"roads": "alice", "trees": "bob"},
                         "houses released")
        await self.lock(alice, a, "houses")
        alice.command("release")
        await self.until(lambda: "houses" not in self.project.locks and alice.held == "",
                         "release")

    async def test_edit_just_before_switching_is_not_lost(self):
        alice, a, bob, b = await self.two_mappers()
        await self.lock(alice, a, "roads")
        alice.add("roads", "E\tLast\tminute\t\n")
        alice.command("lock", "trees")
        await self.until(lambda: alice.held == "trees" and bob.content() == alice.content(), "flush")
        self.assertIn(("roads", "E\tLast\tminute\t\n"), bob.content())

    async def test_large_burst(self):
        alice, a, bob, b = await self.two_mappers()
        await self.lock(alice, a, "trees")
        for i in range(6000):
            alice.add("trees", f"E\tTree\t{{0123456789ABCDEF}}Prefabs/Vegetation/Tree.et\t\nv\tcoords\t3\t{i} 0 {i}")
        started = time.monotonic()
        await self.until(lambda: len(bob.objects) == len(alice.objects), "6000 objects", 60)
        print(f"\n  6000 objects propagated in {time.monotonic() - started:.1f}s", end="")
        self.assertEqual(bob.content(), alice.content())

    async def test_latest_choice_of_layer_wins(self):
        alice, a, bob, b = await self.two_mappers()
        await self.lock(alice, a, "roads")
        for layer in ("houses", "trees", "houses", "trees"):  # faster than the answers
            alice.command("lock", layer)
            await asyncio.sleep(0.03)
        await self.until(lambda: alice.held == "trees" and self.project.locks == {"trees": "alice"}
                         and a.requested is None and a.wanted is None, "last choice")

        # back to the layer already held before the other request is answered
        alice.command("lock", "houses")
        await asyncio.sleep(0.03)
        alice.command("lock", "trees")
        await asyncio.sleep(1.0)
        self.assertEqual((alice.held, self.project.locks), ("trees", {"trees": "alice"}))

        # releasing right after choosing leaves nothing locked
        alice.command("lock", "roads")
        alice.command("release")
        await asyncio.sleep(1.0)
        self.assertEqual((alice.held, self.project.locks), ("", {}))

    async def test_nobody_can_take_a_lock(self):
        alice, a, bob, b = await self.two_mappers()
        await self.lock(bob, b, "houses")
        owner = next(m for m in self.project.members.values() if m.user == "alice")
        owner.admin = True  # neither the owner nor an administrator
        self.hub.dispatch(self.project, owner, "force_release", {"layer": "houses"})
        alice.command("lock", "houses")
        await asyncio.sleep(0.5)
        self.assertEqual(self.project.locks, {"houses": "bob"})
        self.assertEqual(alice.held, "")

    async def test_host_gets_a_short_id_others_join_with(self):
        alice, a, bob, b = await self.two_mappers()
        self.assertEqual(len(self.sid), 6)
        self.assertLessEqual(set(self.sid), set(common.SESSION_ID_ALPHABET))
        for name in ("session.txt", "last-session.txt"):
            text = (alice.directory / name).read_text()
            self.assertIn(f"session={self.sid}\n", text)
            self.assertNotIn("create=1", text)
        await self.until(lambda: alice.header.get("SESSION") == self.sid, "ID shown in the editor")
        carol, c = self.mapper("carol", " " + self.sid.lower() + " ")  # typed by hand
        await self.until(lambda: carol.content() == alice.content(), "join with a lower case ID")
        self.assertEqual(list(self.hub.live), [self.sid])

    async def test_wrong_id(self):
        world, client = self.mapper("alice", "ZZZZZZ")
        session = world.directory / "session.txt"
        await self.until(lambda: not session.exists() and "no session" in client.status, "refusal")
        await asyncio.sleep(0.5)
        self.assertEqual(self.hub.live, {})
        self.assertEqual(len(self.hub._wrong_ids["alice"]), 1)  # not retried
        # the client is still there for the next attempt
        session.write_text(f"server={self.url}\ncreate=1\n")
        await self.until(lambda: len(self.hub.live) == 1, "hosting after a mistake")

    async def test_overwrite_with_others_connected_is_given_up(self):
        alice, a, bob, b = await self.two_mappers()
        session = alice.directory / "session.txt"
        session.write_text(f"server={self.url}\nsession={self.sid}\noverwrite=1\n")
        await self.until(lambda: not session.exists() and "cannot be replaced" in a.status, "refusal")
        kept = self.project.entities.copy()
        bob.command("leave")
        await self.until(lambda: not self.project.members, "everyone gone")
        await asyncio.sleep(0.5)
        self.assertEqual(self.project.entities, kept)

    async def test_two_hosts_get_different_sessions(self):
        alice, a = await self.host("alice")
        first = self.sid
        bob, b = await self.host("bob")
        self.assertNotEqual(first, self.sid)
        self.assertEqual(self.hub.live[first].owner, "alice")
        self.assertEqual(self.project.owner, "bob")

    async def test_server_restart_keeps_state(self):
        alice, a, bob, b = await self.two_mappers()
        await self.lock(alice, a, "roads")
        alice.add("roads", "E\tbefore\tx\t\n")
        await self.until(lambda: bob.content() == alice.content(), "before restart")
        await self.stop_server()
        alice.add("roads", "E\twhile-down\tx\t\n")
        await asyncio.sleep(0.5)
        await self.start_server()
        await self.until(lambda: bob.content() == alice.content() and len(alice.objects) == 5,
                         "after restart", 30)
        self.assertEqual(alice.held, "roads")

    async def test_resync_discards_stray_edits(self):
        alice, a, bob, b = await self.two_mappers()
        stray = bob.add("roads", "E\tstray\tx\t\n")  # not allowed: bob holds nothing
        await asyncio.sleep(0.4)
        self.assertNotIn(("roads", "E\tstray\tx\t\n"), alice.content())
        bob.command("resync")
        await self.until(lambda: bob.content() == alice.content(), "resync")

    async def test_wrong_world_is_not_touched(self):
        alice, a, bob, b = await self.two_mappers()
        other = FakeWorld(self.root / "wb" / "carol", world="Worlds/Other/other.ent")
        other.add("mine", "E\tkeep\tme\t\n")
        carol, c = self.mapper("carol", self.sid, other)
        await self.until(lambda: c.user == "carol" and "open the world" in c.status, "warning")
        await asyncio.sleep(0.3)
        self.assertEqual(carol.content(), {("mine", "E\tkeep\tme\t\n")})

    async def test_leave(self):
        alice, a, bob, b = await self.two_mappers()
        await self.lock(bob, b, "trees")
        bob.command("leave")
        await self.until(lambda: self.project.locks == {}
                         and sorted(self.project.members) == ["alice"], "leave")


class Security(Base):
    def context(self):
        context = ssl.create_default_context()
        context.check_hostname = False
        context.verify_mode = ssl.CERT_NONE
        return context

    async def login(self, ws, key, fingerprint=None):
        challenge = json.loads(await ws.recv())
        public = common.public_raw(key.public_key())
        payload = common.auth_payload(bytes.fromhex(fingerprint or self.fingerprint),
                                      common.unb64(challenge["nonce"]), public)
        await ws.send(json.dumps({"t": "auth", "key": common.b64(public), "sig": common.b64(key.sign(payload))}))
        return json.loads(await ws.recv())

    async def test_authentication(self):
        _, known = self.new_key("dana")
        _, stranger = self.new_key("mallory", register=False)
        async with connect(self.url, ssl=self.context()) as ws:
            self.assertEqual((await self.login(ws, known))["t"], "welcome")
        async with connect(self.url, ssl=self.context()) as ws:
            self.assertEqual((await self.login(ws, stranger))["code"], "auth")
        # a signature made for another server's certificate is useless here
        async with connect(self.url, ssl=self.context()) as ws:
            self.assertEqual((await self.login(ws, known, "00" * 32))["code"], "auth")
        # nothing is accepted before authentication
        async with connect(self.url, ssl=self.context()) as ws:
            await ws.recv()
            await ws.send(json.dumps({"t": "open", "session": "", "create": True}))
            self.assertEqual(json.loads(await ws.recv())["code"], "auth")
        self.assertEqual(self.hub.live, {})

    async def test_tls_1_3_only(self):
        context = self.context()
        context.maximum_version = ssl.TLSVersion.TLSv1_2
        with self.assertRaises((ssl.SSLError, ConnectionError, OSError)):
            async with connect(self.url, ssl=context):
                pass

    async def test_removed_user_is_disconnected(self):
        _, key = self.new_key("erin")
        async with connect(self.url, ssl=self.context()) as ws:
            await self.login(ws, key)
            self.assertTrue(self.hub.users.remove("erin"))
            await ws.send(json.dumps({"t": "open", "session": "", "create": True}))
            with self.assertRaises(ConnectionClosed):
                await ws.recv()

    async def test_changes_outside_the_lock_are_rejected(self):
        _, key = self.new_key("frank")
        async with connect(self.url, ssl=self.context()) as ws:
            await self.login(ws, key)
            await ws.send(json.dumps({"t": "open", "session": "", "create": True, "world": "a.ent"}))
            sid = json.loads(await ws.recv())["session"]
            await ws.recv()  # locks
            await ws.send(json.dumps({"t": "seed", "layers": ["a", "b"], "entities": [["1", "a", "x"]],
                                      "done": True}))
            await ws.recv()
            await ws.send(json.dumps({"t": "lock", "layer": "b"}))
            while json.loads(await ws.recv())["t"] != "lock_result":
                pass
            await ws.send(json.dumps({"t": "changes", "rid": 1, "ops": [
                ["p", "1", "a", "hacked"], ["p", "1", "b", "stolen"], ["d", "1"], ["p", "2", "a", "new"]]}))
            replies = [json.loads(await ws.recv()) for _ in range(2)]
        self.assertEqual(replies[0]["ops"], [["p", "1", "a", "x"], ["d", "2"]])
        self.assertEqual(replies[1]["rejected"], 4)
        self.assertEqual(self.hub.live[sid].entities["1"][1], "x")

    async def join(self, sockets, name, session_id):
        path = self.root / "keys" / name
        key = common.load_or_create_key(path)
        if common.public_raw(key.public_key()) not in self.hub.users.users():
            self.hub.users.add(name, common.public_openssh(key.public_key()), False)
        ws = await connect(self.url, ssl=self.context())
        sockets.append(ws)
        await self.login(ws, key)
        await ws.send(json.dumps({"t": "open", "session": session_id, "create": not session_id, "world": "w.ent"}))
        return ws, json.loads(await ws.recv())

    async def test_guessing_ids_is_slowed_down(self):
        sockets = []
        try:
            ws, reply = await self.join(sockets, "owner", "")
            sid = reply["session"]
            await ws.send(json.dumps({"t": "seed", "layers": [], "entities": [], "done": True}))
            guesser, reply = await self.join(sockets, "guesser", "AAAAAA")
            self.assertEqual(reply["code"], "no_session")
            for _ in range(server.MAX_WRONG_IDS - 1):
                await guesser.send(json.dumps({"t": "open", "session": "../../etc"}))
                self.assertEqual(json.loads(await guesser.recv())["code"], "no_session")
            # from now on even the right ID is refused, for a while
            await guesser.send(json.dumps({"t": "open", "session": sid}))
            self.assertEqual(json.loads(await guesser.recv())["code"], "slow_down")
            _, reply = await self.join(sockets, "friend", sid)
            self.assertEqual(reply["t"], "opened")
        finally:
            for ws in sockets:
                await ws.close()

    async def test_capacity(self):
        sockets = []
        try:
            ids = []
            for i in range(server.MAX_PROJECTS):
                ws, reply = await self.join(sockets, f"owner{i}", "")
                self.assertEqual(reply["t"], "opened")
                ids.append(reply["session"])
                await ws.send(json.dumps({"t": "seed", "layers": [], "entities": [], "done": True}))
            _, reply = await self.join(sockets, "late", "")
            self.assertEqual(reply["code"], "capacity")
            for i in range(server.MAX_USERS - 1):
                _, reply = await self.join(sockets, f"user{i}", ids[0])
                self.assertEqual(reply["t"], "opened", reply)
            _, reply = await self.join(sockets, "eleventh", ids[0])
            self.assertEqual(reply["code"], "full")
        finally:
            for ws in sockets:
                await ws.close()


if __name__ == "__main__":
    unittest.main()
