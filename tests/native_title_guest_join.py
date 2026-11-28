"""Group Lua-free stock host and guest travel through the private co-op transport."""

import asyncio
from contextlib import AsyncExitStack
from pathlib import Path
import re
import secrets
import uuid

from tools.silverfish import link, native_host_save, native_title_entry, runtime, udp_ownership
from tools.silverfish.embedded_engine import _current_startup, assert_private_saved_tree
from tools.silverfish.local_bridge import LocalBridge, LocalCommandNotSubmitted, NativeTitleStartup
from tools.silverfish.title_handoff import _isolated_stock_title
from tools.silverfish.travel import OBSERVATORY


PROTOCOL_VERSION = 1
INSTANCE_SEED = 162252
GAME_MILLISECONDS = 110910139
STOCK_PORT = 7777
LOOPBACK = "127.0.0.1"
UUID = re.compile(r"[0-9a-f]{32}\Z")


def fixture_pair_directory(mailbox: Path, role: str) -> Path:
    case = mailbox.parents[4]
    pair = case.parent.parent
    shared = pair / "native-pair"
    if (case.name != "native-title-cold" or case.parent.name != role
            or not re.fullmatch(r"portable-title-[0-9a-f]{8}", pair.name)
            or shared.resolve(strict=True) != shared or not shared.is_dir()):
        raise ValueError("Use the paired isolated native title fixture")
    return shared


def build_id(image: Path) -> str:
    version = runtime.read_json(image.parents[3] / runtime.PORTABLE_STAGE_MANIFEST, limit=65536)["mod_version"]
    if not re.fullmatch(r"[A-Za-z0-9_.-]{1,128}", version):
        raise ValueError("Invalid staged co-op build version")
    return version


def read_rows(lane, tag):
    raw = lane.read_status()
    assert raw is not None, "The native pair command lane has no status publication"
    return status_rows(raw, tag)


def status_rows(raw, tag):
    return [row.split("\t")[1:] for row in raw.splitlines() if row.startswith(tag + "\t")]


def pawn_name(value):
    return isinstance(value, str) and value.startswith(f"Player_FP_C {OBSERVATORY}.") and ":PersistentLevel." in value


def profile_saves(profile):
    saved = profile / "Saved"
    return {path.relative_to(saved).as_posix(): runtime._file_sha256(path)
            for path in (saved / "SaveGames").rglob("*") if path.is_file()}


async def wait_json(path, timeout):
    async with asyncio.timeout(timeout):
        while True:
            try:
                return runtime.read_json(path, limit=8192)
            except (FileNotFoundError, PermissionError):
                await asyncio.sleep(.05)


async def verify_host_capture(engine, hosted, peer, *, timeout):
    """Exercise the host game-thread save command while stock travel keeps the peer connected."""
    game = engine.bridge
    lane = game.local_bridge
    owner = native_host_save.SaveScope(engine.profile, hosted["scope"])
    other = native_host_save.SaveScope(engine.profile, uuid.uuid4().hex)
    native_host_save.directory(other).mkdir(exist_ok=False)
    generation = native_host_save.new_slot()
    path = native_host_save.slot_path(owner, generation)
    assert not path.exists() and not native_host_save.slot_path(other, generation).exists()
    assert_private_saved_tree(engine.profile)
    before = profile_saves(engine.profile)
    assert before
    sequence = peer["sequence"]
    receipts = {}
    progress = game.directory / "native-title-host-capture-progress.json"

    async def capture(label, scope, result):
        nonlocal sequence
        runtime.write_json(progress, {"step": label, "stage": "submit", "generation": generation, "receipts": receipts})
        request = uuid.uuid4().hex
        raw = await lane.command(f"{request}\tnative-host-capture\t{scope}\t{generation}\n".encode("ascii"), timeout)
        frame = game._parse_status(raw, cache=False)
        assert frame is not None and frame["sequence"] > sequence, raw
        assert (frame.get("mode"), frame.get("state"), frame.get("map"), frame.get("save_scope"),
                frame.get("remote_clients"), frame.get("server_connection")) == (
                    "host", "hosting", OBSERVATORY, owner.id, 1, False), raw
        assert status_rows(raw, "native-host-peer") == [[str(peer["slot"]), peer["pawn"]]], raw
        ack = frame.get("ack", {})
        assert (ack.get("id"), ack.get("result")) == (request, result), raw
        sequence = frame["sequence"]
        receipts[label] = {"sequence": sequence, "result": result, "message": ack["message"]}
        runtime.write_json(progress, {"step": label, "stage": "received", "generation": generation, "receipts": receipts})
        return frame

    await capture("wrong_scope", other.id, "error")
    assert profile_saves(engine.profile) == before and not path.exists()
    frame = await capture("capture", owner.id, "accepted")
    captured = frame.get("native_host_save", {})
    expected = {"state": "captured", "slot": generation, "map": OBSERVATORY, "pawn": hosted["pawn"],
                "seed": INSTANCE_SEED}
    assert all(captured.get(key) == value for key, value in expected.items()), captured
    assert all(type(captured.get(key)) is int and captured[key] >= 0
               for key in ("backpack_count", "equipment_count")), captured
    record = native_host_save.record(owner, generation, OBSERVATORY)
    native_host_save.verify_record(owner, record)
    relative = path.relative_to(engine.profile / "Saved").as_posix()
    after = {**before, relative: record["sha256"]}
    assert profile_saves(engine.profile) == after, "Host capture changed a file outside the new scoped generation"
    await capture("duplicate", owner.id, "error")
    assert profile_saves(engine.profile) == after, "Duplicate capture changed the stock save tree"
    native_host_save.verify_record(owner, record)
    return {"scope": owner.id, "record": record, "stock_capture": captured, "receipts": receipts,
            "only_new_scoped_generation_written": True}


async def verify_guest_of_native_host(engine, hosted, *, timeout=30) -> dict:
    """Keep the host's proven stock world active while the guest uses its native title lane."""
    boot = _current_startup(())
    assert boot.pid == engine.pid
    game = engine.bridge
    lane = game.local_bridge
    assert lane is not None and hosted["map"] == OBSERVATORY
    shared = fixture_pair_directory(game.directory, "host")
    port = hosted["loopback_port"]
    session, epoch, scope, guest_id = (uuid.uuid4().hex for _ in range(4))
    admission = {"guest_id": guest_id, "character_id": scope, "credential": secrets.token_urlsafe(32),
                 "protocol_version": PROTOCOL_VERSION, "game_build": build_id(boot.image)}
    descriptor = {"session": session, "epoch": epoch, "scope": scope, "map": OBSERVATORY,
                  "seed": INSTANCE_SEED, "clock_ms": GAME_MILLISECONDS, "protocol_version": PROTOCOL_VERSION,
                  "game_build": admission["game_build"]}
    disconnected = asyncio.Event()
    peer_observed = asyncio.Event()
    proof = {}
    observation = {}
    observed_state = None
    progress_path = game.directory / "native-title-host-peer-progress.json"

    def admit(candidate):
        values = {key: value for key, value in candidate.items() if key != "runtime_id"}
        if values != admission or not UUID.fullmatch(candidate.get("runtime_id", "")):
            return {"accepted": False, "reason": "invalid_fixture_credential"}
        return {"accepted": True, "character_id": scope, "native_guest_world": descriptor}

    def retired(peer):
        if peer == guest_id:
            disconnected.set()
            peer_observed.set()

    def host_state(frame, count):
        return (frame.get("sequence", 0) >= hosted["sequence"]
                and (frame.get("mode"), frame.get("state"), frame.get("map"), frame.get("save_scope"),
                     frame.get("remote_clients"), frame.get("server_connection"))
                == ("host", "hosting", OBSERVATORY, hosted["scope"], count, False))

    def on_request(peer, request):
        nonlocal observed_state
        if (peer != guest_id or (request.get("session"), request.get("epoch"), request.get("scope"))
                != (session, epoch, scope)):
            return {"accepted": False, "reason": "native_pair_scope_mismatch"}
        action = request.get("action")
        raw = lane.read_status()
        frame = game._parse_status(raw, cache=False) if raw else None
        rows = status_rows(raw, "native-host-peer") if raw else []
        route = relay.guest_endpoint(guest_id)
        stats = relay.statistics()
        current = {"action": action, "sequence": (frame or {}).get("sequence"), "clients": (frame or {}).get("remote_clients"),
                   "peers": rows, "route": route, "queued": stats["game_packets_queued"],
                   "delivered": stats["game_packets_delivered"]}
        state = (action, current["sequence"], current["clients"], rows)
        if state != observed_state:
            runtime.write_json(progress_path, current)
            observed_state = state
        observation.update(current)
        ready = {"accepted": False, "reason": "not_ready", "observation": current}
        if action == "native-pair-connected":
            if not frame or not host_state(frame, 1) or not rows:
                return ready
            assert len(rows) == 1 and len(rows[0]) == 2 and rows[0][0] == "1" and pawn_name(rows[0][1]), rows
            assert rows[0][1] != hosted["pawn"] and game.status_source == "memory"
            assert route and route[0] == LOOPBACK and relay.connected(guest_id)
            udp_ownership.verify_loopback_socket(engine.pid, route[1])
            assert stats["game_packets_queued"] > 0 and stats["game_packets_delivered"] > 0, stats
            if "host_peer" not in proof:
                proof.update(host_peer={"slot": 1, "pawn": rows[0][1], "sequence": frame["sequence"],
                                       "loopback_relay_port": route[1]},
                             game_packets={"to_guest": stats["game_packets_queued"], "from_guest": stats["game_packets_delivered"]})
                peer_observed.set()
            return {"accepted": True, "host_peer": proof["host_peer"]}
        if action == "native-pair-capture-complete":
            capture = proof.get("checkpoint_capture")
            if not capture or not frame or not host_state(frame, 1):
                return ready
            return {"accepted": True, "generation": capture["record"]["slot"],
                    "sha256": capture["record"]["sha256"]}
        if action == "native-pair-same-peer" and "host_peer" in proof:
            if not frame or not host_state(frame, 1) or not rows:
                return ready
            prior = proof["host_peer"]
            assert rows == [[str(prior["slot"]), prior["pawn"]]]
            assert route == (LOOPBACK, prior["loopback_relay_port"])
            proof["same_peer"] = True
            return {"accepted": True, "host_peer": prior}
        if action == "native-pair-left" and proof.get("same_peer"):
            if not frame or not host_state(frame, 0) or rows or frame["sequence"] <= proof["host_peer"]["sequence"]:
                return ready
            proof.setdefault("host_peer_retired", frame["sequence"])
            return {"accepted": True, "host_peer_retired": proof["host_peer_retired"]}
        return {"accepted": False, "reason": "unexpected_native_pair_action"}

    initial = await game.wait_for(lambda frame: host_state(frame, 0), timeout, interval=.025)
    assert not read_rows(lane, "native-host-peer")
    identity = link.make_server_identity()
    async with AsyncExitStack() as stack:
        relay = await link.start_host(LOOPBACK, 0, LOOPBACK, port, identity, admit, retired, on_request=on_request)
        stack.push_async_callback(relay.close)
        assert relay.address[0] == LOOPBACK and relay.address[1] not in (port, STOCK_PORT)
        udp_ownership.verify_loopback_socket(engine.pid, relay.address[1])
        runtime.write_json(shared / "rendezvous.json", {"port": relay.address[1], "certificate": identity.certificate_pem,
                                                        "admission": admission})
        async with asyncio.timeout(timeout * 2):
            await peer_observed.wait()
            assert "host_peer" in proof and not disconnected.is_set(), (proof, observation)
            proof["checkpoint_capture"] = await verify_host_capture(engine, hosted, proof["host_peer"], timeout=timeout)
            await disconnected.wait()
        assert set(proof) == {"host_peer", "game_packets", "checkpoint_capture", "same_peer", "host_peer_retired"}, (proof, observation)
        last_capture = proof["checkpoint_capture"]["receipts"]["duplicate"]["sequence"]
        assert proof["host_peer_retired"] > last_capture > proof["host_peer"]["sequence"] >= initial["sequence"]
    return {"verified": True, "pid": engine.pid, "session": session, "epoch": epoch, "scope": scope,
            "initial_clients": 0, "connected_clients": 1, "final_clients": 0, **proof}


async def verify_native_title_guest_join(engine, *, timeout=30) -> dict:
    """Use the real admitted loopback relay to enter and leave the native host world."""
    boot = _current_startup(())
    assert boot.pid == engine.pid
    game = engine.bridge
    assert game.local_bridge is None
    profile = engine.profile
    saved = profile / "Saved"
    assert_private_saved_tree(profile)
    shared = fixture_pair_directory(game.directory, "guest")
    assert profile.is_relative_to(game.directory.parents[4])

    before = profile_saves(profile)
    assert before, "The native guest proof requires copied stock saves"
    startup = NativeTitleStartup.connect(boot.image)
    assert startup is not None

    async def wait_startup(after=0):
        async with asyncio.timeout(timeout):
            while True:
                raw = startup.read()
                frame = native_title_entry.parse_native_startup(*raw) if raw else None
                title = _isolated_stock_title(frame, saved)
                if title and title[0] > after:
                    return title[0]
                await asyncio.sleep(.025)

    initial_startup = await wait_startup()
    ordinary = LocalBridge.connect(boot.image)
    if ordinary is not None:
        ordinary.close()
        raise AssertionError("The ordinary Lua command lane opened on the native guest")

    rendezvous = await wait_json(shared / "rendezvous.json", timeout)
    admission = rendezvous["admission"]
    assert (admission["protocol_version"], admission["game_build"]) == (PROTOCOL_VERSION, build_id(boot.image))
    assert type(rendezvous["port"]) is int and 1 <= rendezvous["port"] <= 65535
    async with AsyncExitStack() as stack:
        client = await link.start_client(game_pid=engine.pid)
        stack.push_async_callback(client.close)
        request = {**admission, "runtime_id": client.runtime_id}
        denied = await client.connect(LOOPBACK, rendezvous["port"], rendezvous["certificate"],
                                      {**request, "credential": "wrong-fixture-credential"})
        assert denied == {"accepted": False, "reason": "invalid_fixture_credential"} and not client.game_access
        accepted = await client.connect(LOOPBACK, rendezvous["port"], rendezvous["certificate"], request)
        descriptor = accepted.get("native_guest_world", {})
        scope = descriptor.get("scope")
        session = descriptor.get("session")
        epoch = descriptor.get("epoch")
        assert accepted["accepted"] and client.game_access and accepted["character_id"] == scope == admission["character_id"]
        assert all(isinstance(value, str) and UUID.fullmatch(value) for value in (scope, session, epoch))
        assert (descriptor["protocol_version"], descriptor["game_build"], descriptor["map"],
                descriptor["seed"], descriptor["clock_ms"]) == (PROTOCOL_VERSION, admission["game_build"], OBSERVATORY,
                                                               INSTANCE_SEED, GAME_MILLISECONDS)
        assert client.address[0] == LOOPBACK and client.address[1] not in (STOCK_PORT, rendezvous["port"])
        port = client.address[1]
        udp_ownership.verify_loopback_socket(engine.pid, port)
        private = native_host_save.SaveScope(profile, scope)
        slot_directory = native_host_save.directory(private)
        slot_directory.mkdir(parents=True, exist_ok=False)
        assert native_host_save.directory(private) == slot_directory

        async with asyncio.timeout(timeout):
            while (lane := LocalBridge.connect_native_title(boot.image)) is None:
                await asyncio.sleep(.025)
        game.local_bridge = lane
        receipts = {}
        sequence = 0
        guest_stock = {}
        progress = game.directory / "native-title-guest-join-progress.json"

        async def command(label, action, *arguments, expected="accepted", allow_not_submitted=False):
            nonlocal sequence
            runtime.write_json(progress, {"step": label, "stage": "submit", "receipts": receipts, "guest_stock": guest_stock})
            ticket = uuid.uuid4().hex
            try:
                raw = await lane.command(("\t".join((ticket, action, *arguments)) + "\n").encode("ascii"), timeout)
            except LocalCommandNotSubmitted:
                if not allow_not_submitted:
                    raise
                receipts[label] = {"result": "not_submitted"}
                return sequence
            frame = game._parse_status(raw, cache=False)
            assert frame is not None and frame["sequence"] > sequence, raw
            ack = frame.get("ack", {})
            assert (ack.get("id"), ack.get("result")) == (ticket, expected), raw
            sequence = frame["sequence"]
            receipts[label] = {"sequence": sequence, "result": ack["result"], "message": ack["message"]}
            runtime.write_json(progress, {"step": label, "stage": "received", "receipts": receipts, "guest_stock": guest_stock})
            return sequence

        async def idle(expected_scope, after=0):
            return await game.wait_for(lambda frame: _isolated_stock_title(frame, saved)
                                       and frame["sequence"] >= after and "save_scope" in frame
                                       and frame["save_scope"] == expected_scope, timeout, interval=.025)

        def connected(frame):
            return (frame.get("sequence", 0) > receipts["join"]["sequence"]
                    and (frame.get("mode"), frame.get("state"), frame.get("map"), frame.get("save_scope"),
                         frame.get("server_connection")) == ("client", "connected", OBSERVATORY, scope, True))

        async def await_host(action, common):
            last_observation = None
            last_state = None
            try:
                async with asyncio.timeout(timeout):
                    while True:
                        reply = await client.request({"action": action, **common}, timeout=min(timeout, 8))
                        if reply.get("accepted") is True:
                            return reply
                        assert reply.get("reason") == "not_ready", reply
                        latest = reply["observation"]
                        state = (latest["sequence"], latest["clients"], latest["peers"])
                        if state != last_state:
                            runtime.write_json(progress, {"step": action, "stage": "waiting_for_host", "receipts": receipts,
                                                          "host_observation": latest, "guest_stock": guest_stock})
                            last_state = state
                        last_observation = latest
                        await asyncio.sleep(.25)
            except TimeoutError as failure:
                raise RuntimeError(f"The stock host did not settle {action}: {last_observation!r}") from failure

        try:
            sequence = (await idle(None))["sequence"]
            selected = await command("select", "native-save-scope-select", scope)
            await idle(scope, selected)
            joined = await command("join", "native-guest-join", scope, session, epoch, OBSERVATORY, str(port),
                                   str(descriptor["seed"]), str(descriptor["clock_ms"]))
            try:
                current = await game.wait_for(connected, timeout, interval=.025)
            except TimeoutError as failure:
                raise RuntimeError(f"The stock guest did not bind its private save: {lane.read_status()}") from failure
            assert current["sequence"] > joined and game.status_source == "memory"
            rows = read_rows(lane, "native-guest-join")
            prefix = [scope, session, epoch, OBSERVATORY, str(port), str(INSTANCE_SEED), str(GAME_MILLISECONDS), "~"]
            assert len(rows) == 1 and len(rows[0]) == 10 and rows[0][:8] == prefix, rows
            pawn, server_connection = rows[0][8:]
            assert pawn_name(pawn) and server_connection.startswith("IpConnection "), rows
            assert startup.read() is None
            sent, received = client.game_packets_sent, client.game_packets_received
            assert sent > 0 and received > 0
            stock_route = client._game_endpoint
            assert stock_route and stock_route[0] == LOOPBACK and stock_route[1] not in (port, STOCK_PORT)
            udp_ownership.verify_loopback_socket(engine.pid, stock_route[1])
            guest_stock.update(pawn=pawn, connection=server_connection, sequence=current["sequence"],
                               sent=sent, received=received, stock_port=stock_route[1], relay_port=port)
            runtime.write_json(progress, {"step": "join", "stage": "connected", "receipts": receipts, "guest_stock": guest_stock})
            common = {"scope": scope, "session": session, "epoch": epoch}
            paired = await await_host("native-pair-connected", common)
            assert paired["accepted"] and paired["host_peer"]["slot"] == 1 and pawn_name(paired["host_peer"]["pawn"])
            refused = await command("guest_cannot_capture", "native-host-capture", scope, native_host_save.new_slot(),
                                    expected="error", allow_not_submitted=True)
            await game.wait_for(lambda frame: connected(frame) and frame["sequence"] >= refused,
                                timeout, interval=.025)
            assert read_rows(lane, "native-guest-join") == rows and profile_saves(profile) == before
            captured = await await_host("native-pair-capture-complete", common)
            assert native_host_save.SLOT.fullmatch(captured["generation"]) and re.fullmatch(r"[0-9a-f]{64}", captured["sha256"])

            for label, scope_id, session_id in (("wrong_leave_scope", uuid.uuid4().hex, session),
                                                ("wrong_leave_session", scope, uuid.uuid4().hex)):
                refused = await command(label, "native-guest-leave", scope_id, session_id, epoch, expected="error")
                await game.wait_for(lambda frame: connected(frame) and frame["sequence"] >= refused,
                                    timeout, interval=.025)
                assert read_rows(lane, "native-guest-join") == rows, "A refused leave changed the stock guest identity"
            same_peer = await await_host("native-pair-same-peer", common)
            assert same_peer["accepted"] and same_peer["host_peer"] == paired["host_peer"]
            left = await command("leave", "native-guest-leave", scope, session, epoch)
            returned = await idle(None, left + 1)
            guest_stock["title_return_sequence"] = returned["sequence"]
            assert not read_rows(lane, "native-guest-join")
            final_startup = await wait_startup(initial_startup)
            async with asyncio.timeout(timeout):
                while udp_ownership.owns_udp_port(engine.pid, stock_route[1]):
                    await asyncio.sleep(.025)
            retired = await await_host("native-pair-left", common)
            assert retired["accepted"] and retired["host_peer_retired"] > paired["host_peer"]["sequence"]
        finally:
            game.local_bridge = None
            lane.close()
    assert_private_saved_tree(profile)
    assert profile_saves(profile) == before, "Lua-free guest travel changed the copied stock save tree"
    return {"verified": True, "pid": engine.pid, **common, "pawn": pawn, "server_connection": server_connection,
            "game_packets": {"sent": sent, "received": received}, "wrong_credential_denied": True,
            "initial_startup_sequence": initial_startup, "final_startup_sequence": final_startup,
            "title_return_sequence": returned["sequence"], "receipts": receipts, "copied_saves_unchanged": True,
            "stock_connection_closed": True, "host_peer": paired["host_peer"], "host_checkpoint": captured,
            "host_peer_retired": retired["host_peer_retired"]}
