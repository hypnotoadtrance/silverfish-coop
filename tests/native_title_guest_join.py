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
from tools.silverfish.travel import CROSSROADS, OBSERVATORY


PROTOCOL_VERSION = 1
INSTANCE_SEED = 162252
MAX_CLOCK_MILLISECONDS = (2**63 - 1) // 10_000
STOCK_PORT = 7777
LOOPBACK = "127.0.0.1"
MISSING_MAP = "/Game/Classes/Maps/CoopMissingProofMap"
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


def pawn_name(value, map_name):
    return isinstance(value, str) and value.startswith(f"Player_FP_C {map_name}.") and ":PersistentLevel." in value


def host_world_start(raw, map_name):
    rows = status_rows(raw, "native-host-world-start")
    assert len(rows) == 1 and len(rows[0]) == 4 and rows[0][0] == map_name, rows
    _, seed, clock, static = rows[0]
    seed, clock, static = int(seed), int(clock), None if static == "-" else int(static)
    assert -(2**31) <= seed < 2**31 and 0 < clock <= MAX_CLOCK_MILLISECONDS, rows
    assert static is None or -(2**31) <= static < 2**31, rows
    return {"map": map_name, "seed": seed, "clock_ms": clock, "static_seed": static}


def qualified_roster(frame, count):
    roster = frame.get("native_roster", {})
    assert roster.get("state") == "qualified" and roster.get("count") == count, roster
    assert re.fullmatch(r"d[1-9][0-9]*", roster.get("driver", "")), roster
    assert isinstance(roster.get("connections"), list) and len(roster["connections"]) == count, roster
    return roster


def ready_roster_peer(frame, pawn, map_name):
    roster = qualified_roster(frame, 1)
    member, = roster["connections"]
    assert (member["state"], member["pawn"]) == ("ready", pawn), member
    assert re.fullmatch(r"c[1-9][0-9]*", member["id"]), member
    assert member["connection"].startswith("IpConnection "), member
    assert member["controller"].startswith(f"PlayerControler_FP_C {map_name}."), member
    return {"driver": roster["driver"], **member}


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
    map_name = hosted["map"]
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
                    "host", "hosting", map_name, owner.id, 1, False), raw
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
    expected = {"state": "captured", "slot": generation, "map": map_name, "pawn": hosted["pawn"],
                "seed": hosted["seed"]}
    assert all(captured.get(key) == value for key, value in expected.items()), captured
    assert all(type(captured.get(key)) is int and captured[key] >= 0
               for key in ("backpack_count", "equipment_count")), captured
    record = native_host_save.record(owner, generation, map_name)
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
    """Verify two stock listen worlds over the same admitted guest link and campaign."""
    boot = _current_startup(())
    assert boot.pid == engine.pid
    game = engine.bridge
    lane = game.local_bridge
    assert lane is not None and hosted["map"] == OBSERVATORY
    shared = fixture_pair_directory(game.directory, "host")
    port = hosted["loopback_port"]
    session, epoch, next_epoch, scope, guest_id = (uuid.uuid4().hex for _ in range(5))
    admission = {"guest_id": guest_id, "character_id": scope, "credential": secrets.token_urlsafe(32),
                 "protocol_version": PROTOCOL_VERSION, "game_build": build_id(boot.image)}
    descriptor = {"session": session, "epoch": epoch, "scope": scope, "protocol_version": PROTOCOL_VERSION,
                  "game_build": admission["game_build"], **host_world_start(lane.read_status(), OBSERVATORY)}
    assert descriptor["seed"] == INSTANCE_SEED, descriptor
    future = None
    destination_stats = None
    disconnected, guest_held, peer_rejoined = (asyncio.Event() for _ in range(3))
    proof = {}
    observation = {}
    observed_state = None
    progress_path = game.directory / "native-title-host-peer-progress.json"
    save_before = profile_saves(engine.profile)

    def admit(candidate):
        values = {key: value for key, value in candidate.items() if key != "runtime_id"}
        if values != admission or not UUID.fullmatch(candidate.get("runtime_id", "")):
            return {"accepted": False, "reason": "invalid_fixture_credential"}
        return {"accepted": True, "character_id": scope, "native_guest_world": descriptor}

    def retired(peer):
        if peer == guest_id:
            disconnected.set()

    def host_state(frame, map_name, count):
        return (frame.get("sequence", 0) >= hosted["sequence"]
                and (frame.get("mode"), frame.get("state"), frame.get("map"), frame.get("save_scope"),
                     frame.get("remote_clients"), frame.get("server_connection"))
                == ("host", "hosting", map_name, hosted["scope"], count, False))

    def on_request(peer, request):
        nonlocal observed_state
        action = request.get("action")
        source_action = action in {"native-pair-connected", "native-pair-hold-ready"}
        if (peer != guest_id or (request.get("session"), request.get("epoch"), request.get("scope"))
                != (session, epoch if source_action else next_epoch, scope)):
            return {"accepted": False, "reason": "native_pair_scope_mismatch"}
        raw = lane.read_status()
        frame = game._parse_status(raw, cache=False) if raw else None
        rows = status_rows(raw, "native-host-peer") if raw else []
        route = relay.guest_endpoint(guest_id)
        stats = relay.statistics()
        current = {"action": action, "sequence": (frame or {}).get("sequence"), "map": (frame or {}).get("map"),
                   "clients": (frame or {}).get("remote_clients"), "peers": rows, "route": route,
                   "queued": stats["game_packets_queued"], "delivered": stats["game_packets_delivered"]}
        state = (action, current["map"], current["sequence"], current["clients"], rows)
        if state != observed_state:
            runtime.write_json(progress_path, current)
            observed_state = state
        observation.update(current)
        ready = {"accepted": False, "reason": "not_ready", "observation": current}
        if action in {"native-pair-connected", "native-pair-rejoined"}:
            map_name = OBSERVATORY if source_action else CROSSROADS
            if not frame or not host_state(frame, map_name, 1) or not rows or not source_action and future is None:
                return ready
            host_pawn = hosted["pawn"] if source_action else proof["zone"]["host"]["pawn"]
            assert len(rows) == 1 and len(rows[0]) == 2 and rows[0][0] == "1" and pawn_name(rows[0][1], map_name), rows
            assert rows[0][1] != host_pawn and game.status_source == "memory"
            assert route and route[0] == LOOPBACK and relay.connected(guest_id)
            udp_ownership.verify_loopback_socket(engine.pid, route[1])
            before = {} if source_action else destination_stats
            traffic = {key: stats[name] - before.get(name, 0) for key, name in (
                ("to_guest", "game_packets_queued"), ("from_guest", "game_packets_delivered"))}
            assert all(count > 0 for count in traffic.values()), stats
            peer_key = "initial_host_peer" if source_action else "host_peer"
            traffic_key = "initial_game_packets" if source_action else "game_packets"
            identified = ready_roster_peer(frame, rows[0][1], map_name)
            assert identified["driver"] == (source_driver if source_action else proof["zone"]["driver"]), identified
            if not source_action:
                assert identified["id"] != proof["initial_host_peer"]["roster"]["id"], identified
            proof.setdefault(peer_key, {"slot": 1, "pawn": rows[0][1], "sequence": frame["sequence"],
                                        "loopback_relay_port": route[1], "roster": identified})
            proof.setdefault(traffic_key, traffic)
            if source_action:
                return {"accepted": True, "host_peer": proof[peer_key], "next_epoch": next_epoch}
            peer_rejoined.set()
            return {"accepted": True, "host_peer": proof[peer_key]}
        if action == "native-pair-hold-ready":
            if not frame or not host_state(frame, OBSERVATORY, 0) or rows or "initial_host_peer" not in proof:
                return ready
            assert qualified_roster(frame, 0)["driver"] == source_driver
            proof.setdefault("source_peer_retired", frame["sequence"])
            guest_held.set()
            return {"accepted": True, "source_peer_retired": proof["source_peer_retired"]}
        if action == "native-pair-zone-ready":
            if not future or not frame or not host_state(frame, CROSSROADS, 0) or rows:
                return ready
            return {"accepted": True, "native_guest_world": future}
        if action == "native-pair-capture-complete":
            capture = proof.get("checkpoint_capture")
            if not capture or not frame or not host_state(frame, CROSSROADS, 1):
                return ready
            return {"accepted": True, "generation": capture["record"]["slot"],
                    "sha256": capture["record"]["sha256"]}
        if action == "native-pair-same-peer" and "host_peer" in proof:
            if not frame or not host_state(frame, CROSSROADS, 1) or not rows:
                return ready
            prior = proof["host_peer"]
            assert rows == [[str(prior["slot"]), prior["pawn"]]]
            assert route == (LOOPBACK, prior["loopback_relay_port"])
            assert ready_roster_peer(frame, prior["pawn"], CROSSROADS) == prior["roster"]
            proof["same_peer"] = True
            return {"accepted": True, "host_peer": prior}
        if action == "native-pair-left" and proof.get("same_peer"):
            if not frame or not host_state(frame, CROSSROADS, 0) or rows or frame["sequence"] <= proof["host_peer"]["sequence"]:
                return ready
            assert qualified_roster(frame, 0)["driver"] == proof["zone"]["driver"]
            proof.setdefault("host_peer_retired", frame["sequence"])
            return {"accepted": True, "host_peer_retired": proof["host_peer_retired"]}
        return {"accepted": False, "reason": "unexpected_native_pair_action"}

    async def request_zone(label, owner, source, destination, expected):
        runtime.write_json(progress_path, {"action": "native-host-zone", "phase": label, "source": source, "destination": destination})
        ticket = uuid.uuid4().hex
        raw = await lane.command(f"{ticket}\tnative-host-zone\t{owner}\t{source}\t{destination}\n".encode("ascii"), timeout)
        frame = game._parse_status(raw, cache=False)
        ack = frame["ack"]
        assert (ack["id"], ack["result"]) == (ticket, expected), raw
        return {"sequence": frame["sequence"], "result": ack["result"], "message": ack["message"]}

    initial = await game.wait_for(lambda frame: host_state(frame, OBSERVATORY, 0), timeout, interval=.025)
    assert not read_rows(lane, "native-host-peer")
    source_driver = qualified_roster(initial, 0)["driver"]
    identity = link.make_server_identity()
    async with AsyncExitStack() as stack:
        relay = await link.start_host(LOOPBACK, 0, LOOPBACK, port, identity, admit, retired, on_request=on_request)
        stack.push_async_callback(relay.close)
        assert relay.address[0] == LOOPBACK and relay.address[1] not in (port, STOCK_PORT)
        udp_ownership.verify_loopback_socket(engine.pid, relay.address[1])
        runtime.write_json(shared / "rendezvous.json", {"port": relay.address[1], "certificate": identity.certificate_pem,
                                                        "admission": admission})
        async with asyncio.timeout(timeout * 3):
            await guest_held.wait()
            assert not disconnected.is_set() and profile_saves(engine.profile) == save_before
            zone_receipts = {}
            for label, owner, source, destination in (
                ("wrong_scope", uuid.uuid4().hex, OBSERVATORY, CROSSROADS),
                ("wrong_source", hosted["scope"], CROSSROADS, OBSERVATORY),
                ("missing_destination", hosted["scope"], OBSERVATORY, MISSING_MAP),
            ):
                refused = await request_zone(label, owner, source, destination, "error")
                await game.wait_for(lambda frame: host_state(frame, OBSERVATORY, 0)
                                    and frame["sequence"] >= refused["sequence"], timeout, interval=.025)
                assert read_rows(lane, "native-host-resume") == [[hosted["scope"], hosted["generation"], OBSERVATORY,
                                                                str(port), hosted["pawn"]]]
                assert profile_saves(engine.profile) == save_before
                zone_receipts[label] = refused

            old_relay_port = proof["initial_host_peer"]["loopback_relay_port"]
            with relay.hold_game_routes():
                travel = await request_zone("travel", hosted["scope"], OBSERVATORY, CROSSROADS, "accepted")
                try:
                    arrival = await game.wait_for(lambda frame: host_state(frame, CROSSROADS, 0)
                                                  and frame["sequence"] > travel["sequence"], timeout, interval=.025)
                except TimeoutError as failure:
                    raise RuntimeError(f"The native host did not open the Crossroads listener: {lane.read_status()}") from failure
                raw = lane.read_status()
                rows = status_rows(raw, "native-host-resume")
                assert len(rows) == 1 and rows[0][:4] == [hosted["scope"], hosted["generation"], CROSSROADS, str(port)], rows
                assert len(rows[0]) == 5 and pawn_name(rows[0][4], CROSSROADS), rows
                assert not status_rows(raw, "native-host-peer")
                destination_driver = qualified_roster(arrival, 0)["driver"]
                assert destination_driver != source_driver
                arrival_world = host_world_start(raw, CROSSROADS)
                assert arrival_world["seed"] == descriptor["seed"], arrival_world
                udp_ownership.verify_loopback_socket(engine.pid, port)
                assert not udp_ownership.owns_udp_port(engine.pid, STOCK_PORT)
                assert profile_saves(engine.profile) == save_before
                await relay.refresh_game_routes()
            route = relay.guest_endpoint(guest_id)
            assert route and route[0] == LOOPBACK and route[1] != old_relay_port and relay.connected(guest_id)
            udp_ownership.verify_loopback_socket(engine.pid, route[1])
            async with asyncio.timeout(timeout):
                while udp_ownership.owns_udp_port(engine.pid, old_relay_port):
                    await asyncio.sleep(.025)
            destination_stats = relay.statistics()
            current_host = {**hosted, **arrival_world, "pawn": rows[0][4], "sequence": arrival["sequence"]}
            proof["zone"] = {"host": current_host, "driver": destination_driver, "receipts": {**zone_receipts, "travel": travel},
                             "outgoing_peer_relay_port_closed": True, "incoming_peer_relay_port": route[1],
                             "source_scope_and_generation_retained": True, "copied_saves_unchanged_during_travel": True}
            future = {**descriptor, **arrival_world, "epoch": next_epoch}
            await peer_rejoined.wait()
            assert not disconnected.is_set(), (proof, observation)
            proof["checkpoint_capture"] = await verify_host_capture(engine, current_host, proof["host_peer"], timeout=timeout)
            await disconnected.wait()
        assert proof.get("same_peer") and "host_peer_retired" in proof, (proof, observation)
        last_capture = proof["checkpoint_capture"]["receipts"]["duplicate"]["sequence"]
        assert proof["host_peer_retired"] > last_capture > proof["host_peer"]["sequence"] > arrival["sequence"]
        assert arrival["sequence"] > proof["source_peer_retired"] > proof["initial_host_peer"]["sequence"] >= initial["sequence"]
    return {"verified": True, "pid": engine.pid, "session": session, "epoch": epoch, "zone_epoch": next_epoch, "scope": scope,
            "initial_world": descriptor, "destination_world": future,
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
        assert (descriptor["protocol_version"], descriptor["game_build"], descriptor["map"], descriptor["seed"]) == (
            PROTOCOL_VERSION, admission["game_build"], OBSERVATORY, INSTANCE_SEED)
        assert type(descriptor["clock_ms"]) is int and 0 < descriptor["clock_ms"] <= MAX_CLOCK_MILLISECONDS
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

        def connected(frame, map_name, after):
            return (frame.get("sequence", 0) >= after
                    and (frame.get("mode"), frame.get("state"), frame.get("map"), frame.get("save_scope"),
                         frame.get("server_connection")) == ("client", "connected", map_name, scope, True))

        def join_args(world, relay_port):
            static = world["static_seed"] if world["static_seed"] is not None else "-"
            return (scope, session, world["epoch"], world["map"], str(relay_port), str(world["seed"]),
                    str(world["clock_ms"]), str(static))

        async def observe_join(label, world, relay_port, sequence, stock_key):
            map_name = world["map"]
            try:
                current = await game.wait_for(lambda frame: connected(frame, map_name, sequence + 1), timeout, interval=.025)
            except TimeoutError as failure:
                raise RuntimeError(f"The stock guest did not bind its private save in {map_name}: {lane.read_status()}") from failure
            assert game.status_source == "memory"
            rows = read_rows(lane, "native-guest-join")
            assert len(rows) == 1 and len(rows[0]) == 10 and rows[0][:8] == list(join_args(world, relay_port)), rows
            pawn, connection = rows[0][8:]
            assert pawn_name(pawn, map_name) and connection.startswith("IpConnection "), rows
            assert startup.read() is None
            sent, received = client.game_packets_sent, client.game_packets_received
            assert sent > 0 and received > 0
            stock_route = client._game_endpoint
            assert stock_route and stock_route[0] == LOOPBACK and stock_route[1] not in (relay_port, STOCK_PORT)
            udp_ownership.verify_loopback_socket(engine.pid, stock_route[1])
            observed_start = read_rows(lane, "native-guest-world-start")
            assert observed_start == [list(join_args(world, relay_port)[1:4]) + list(join_args(world, relay_port)[5:])], observed_start
            stock = {"pawn": pawn, "connection": connection, "sequence": current["sequence"],
                     "sent": sent, "received": received, "stock_port": stock_route[1], "relay_port": relay_port,
                     "world_start": world}
            guest_stock[stock_key] = stock
            runtime.write_json(progress, {"step": label, "stage": "connected", "receipts": receipts, "guest_stock": guest_stock})
            return stock, rows

        async def close_stock_socket(stock_port):
            async with asyncio.timeout(timeout):
                while udp_ownership.owns_udp_port(engine.pid, stock_port):
                    await asyncio.sleep(.025)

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
            joined = await command("join", "native-guest-join", *join_args(descriptor, port))
            initial_stock, rows = await observe_join("join", descriptor, port, joined, "initial")
            common = {"scope": scope, "session": session, "epoch": epoch}
            initial_pair = await await_host("native-pair-connected", common)
            initial_peer = initial_pair["host_peer"]
            next_epoch = initial_pair["next_epoch"]
            assert initial_peer["slot"] == 1 and pawn_name(initial_peer["pawn"], OBSERVATORY)
            assert UUID.fullmatch(next_epoch) and next_epoch != epoch

            # Keep the source socket alive for Unreal's final packet. The
            # successor listens on its own port before authorizing that visit.
            replacement = await client._open_game_socket(LOOPBACK, 0)
            stack.callback(replacement.close)
            new_port = replacement.get_extra_info("sockname")[1]
            assert new_port not in (port, rendezvous["port"], STOCK_PORT)
            udp_ownership.verify_loopback_socket(engine.pid, new_port)
            for label, old_session, old_epoch, new_epoch in (
                ("wrong_departure_session", uuid.uuid4().hex, epoch, next_epoch),
                ("wrong_departure_visit", session, uuid.uuid4().hex, next_epoch),
                ("reused_departure_visit", session, epoch, epoch),
            ):
                refused = await command(label, "native-guest-rejoin", scope, old_session, old_epoch, new_epoch,
                                        CROSSROADS, str(new_port), expected="error")
                await game.wait_for(lambda frame: connected(frame, OBSERVATORY, refused), timeout, interval=.025)
                assert read_rows(lane, "native-guest-join") == rows and profile_saves(profile) == before

            continuing = await command("authorize_crossroads", "native-guest-rejoin", scope, session, epoch,
                                       next_epoch, CROSSROADS, str(new_port))
            held_row = ["ready", scope, session, epoch, next_epoch, CROSSROADS, str(new_port)]

            def held(frame, after):
                return (frame.get("sequence", 0) >= after
                        and (frame.get("mode"), frame.get("state"), frame.get("map"), frame.get("save_scope"),
                             frame.get("server_connection"))
                        == ("client", "disconnected", native_title_entry.MAP, scope, False)
                        and read_rows(lane, "native-guest-rejoin") == [held_row])

            try:
                held_title = await game.wait_for(lambda frame: held(frame, continuing + 1), timeout, interval=.025)
            except TimeoutError as failure:
                raise RuntimeError(f"The stock guest did not hold its private scope at title: {lane.read_status()}") from failure
            assert not read_rows(lane, "native-guest-join")
            await close_stock_socket(initial_stock["stock_port"])
            source_relay = client._transport
            client._transport = replacement
            client.reset_game_endpoint()
            source_relay.close()
            await close_stock_socket(port)
            assert client.game_access and client.address == (LOOPBACK, new_port)
            assert profile_saves(profile) == before
            source_retired = await await_host("native-pair-hold-ready", common)
            assert source_retired["source_peer_retired"] > initial_peer["sequence"]
            guest_stock["held"] = {"scope": scope, "sequence": held_title["sequence"], "authorization": held_row,
                                   "source_stock_and_relay_sockets_closed": True}

            destination_common = {**common, "epoch": next_epoch}
            available = await await_host("native-pair-zone-ready", destination_common)
            destination = available["native_guest_world"]
            assert {key: destination[key] for key in (*destination_common, "map", "seed", "protocol_version", "game_build")} == {
                **destination_common, "map": CROSSROADS, "seed": descriptor["seed"],
                "protocol_version": PROTOCOL_VERSION, "game_build": admission["game_build"]}
            assert type(destination["clock_ms"]) is int and 0 < destination["clock_ms"] <= MAX_CLOCK_MILLISECONDS
            target = join_args(destination, new_port)
            for label, index, wrong in (("wrong_rejoin_session", 1, uuid.uuid4().hex),
                                        ("wrong_rejoin_visit", 2, epoch),
                                        ("wrong_rejoin_map", 3, OBSERVATORY),
                                        ("wrong_rejoin_port", 4, str(port))):
                altered = list(target)
                altered[index] = wrong
                refused = await command(label, "native-guest-join", *altered, expected="error")
                await game.wait_for(lambda frame: held(frame, refused), timeout, interval=.025)
                assert profile_saves(profile) == before

            rejoined = await command("rejoin_crossroads", "native-guest-join", *target)
            current_stock, rows = await observe_join("rejoin_crossroads", destination, new_port, rejoined, "destination")
            assert current_stock["stock_port"] != initial_stock["stock_port"] and current_stock["pawn"] != initial_stock["pawn"]
            assert not read_rows(lane, "native-guest-rejoin")
            paired = await await_host("native-pair-rejoined", destination_common)
            assert paired["host_peer"]["slot"] == 1 and pawn_name(paired["host_peer"]["pawn"], CROSSROADS)
            assert paired["host_peer"]["loopback_relay_port"] != initial_peer["loopback_relay_port"]
            assert client.game_access and profile_saves(profile) == before

            refused = await command("guest_cannot_capture", "native-host-capture", scope, native_host_save.new_slot(),
                                    expected="error", allow_not_submitted=True)
            await game.wait_for(lambda frame: connected(frame, CROSSROADS, refused), timeout, interval=.025)
            assert read_rows(lane, "native-guest-join") == rows and profile_saves(profile) == before
            captured = await await_host("native-pair-capture-complete", destination_common)
            assert native_host_save.SLOT.fullmatch(captured["generation"]) and re.fullmatch(r"[0-9a-f]{64}", captured["sha256"])

            for label, scope_id, session_id, visit in (
                ("wrong_leave_scope", uuid.uuid4().hex, session, next_epoch),
                ("wrong_leave_session", scope, uuid.uuid4().hex, next_epoch),
                ("wrong_leave_visit", scope, session, epoch),
            ):
                refused = await command(label, "native-guest-leave", scope_id, session_id, visit, expected="error")
                await game.wait_for(lambda frame: connected(frame, CROSSROADS, refused), timeout, interval=.025)
                assert read_rows(lane, "native-guest-join") == rows, "A refused leave changed the stock guest identity"
            same_peer = await await_host("native-pair-same-peer", destination_common)
            assert same_peer["host_peer"] == paired["host_peer"]
            left = await command("leave", "native-guest-leave", scope, session, next_epoch)
            returned = await idle(None, left + 1)
            guest_stock["title_return_sequence"] = returned["sequence"]
            assert not read_rows(lane, "native-guest-join")
            final_startup = await wait_startup(initial_startup)
            await close_stock_socket(current_stock["stock_port"])
            retired = await await_host("native-pair-left", destination_common)
            assert retired["host_peer_retired"] > paired["host_peer"]["sequence"]
        finally:
            game.local_bridge = None
            lane.close()
    assert_private_saved_tree(profile)
    assert profile_saves(profile) == before, "Lua-free guest travel changed the copied stock save tree"
    return {"verified": True, "pid": engine.pid, **common, "zone_epoch": next_epoch, "guest_stock": guest_stock,
            "wrong_credential_denied": True, "initial_startup_sequence": initial_startup,
            "final_startup_sequence": final_startup, "title_return_sequence": returned["sequence"],
            "receipts": receipts, "copied_saves_unchanged": True, "stock_connection_closed": True,
            "initial_host_peer": initial_peer, "source_peer_retired": source_retired["source_peer_retired"],
            "host_peer": paired["host_peer"], "host_checkpoint": captured, "host_peer_retired": retired["host_peer_retired"]}
