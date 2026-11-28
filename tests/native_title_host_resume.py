"""Same-process proof for resuming a copied stock host save without co-op Lua."""

import asyncio
from hashlib import sha256
from pathlib import Path
import socket
import uuid

from tools.silverfish import native_host_save, native_title_entry, runtime, udp_ownership
from tools.silverfish.embedded_engine import _current_startup, assert_private_saved_tree
from tools.silverfish.local_bridge import LocalBridge, LocalCommandNotSubmitted, NativeTitleStartup
from tools.silverfish.title_handoff import _isolated_stock_title
from tools.silverfish.travel import OBSERVATORY


GENERATION = "SFCoop_5397f2853ba94f13bc51ef46c15b50c6"
CHECKPOINT_SHA256 = "32f65c8e9b0e9a0536037956539626649a23d3fc533266b4906550edb84deac9"
CHECKPOINT_SIZE = 145462
STOCK_PORT = 7777


async def verify_native_title_host_resume(engine, source: Path, *, timeout=20) -> dict:
    """Run in the isolated embedded worker using a staged copy of the known GVAS."""
    boot = _current_startup(())
    assert boot.pid == engine.pid
    game = engine.bridge
    profile = engine.profile
    saved = profile / "Saved"
    case = game.directory.parents[4]
    assert (case.name == "native-title-cold" and case.resolve(strict=True) == case
            and profile.is_relative_to(case) and game.local_bridge is None), case
    assert source == case / f"{GENERATION}.sav" and source.resolve(strict=True) == source
    assert_private_saved_tree(profile)
    with source.open("rb") as checkpoint_file:
        checkpoint = checkpoint_file.read(CHECKPOINT_SIZE + 1)
    assert len(checkpoint) == CHECKPOINT_SIZE and checkpoint.startswith(b"GVAS")
    assert sha256(checkpoint).hexdigest() == CHECKPOINT_SHA256

    def save_hashes():
        return {path.relative_to(saved).as_posix(): runtime._file_sha256(path)
                for path in (saved / "SaveGames").rglob("*") if path.is_file()}

    before = save_hashes()
    assert before, "The native host proof requires copied stock saves"
    scope, next_scope = (native_host_save.SaveScope(profile, uuid.uuid4().hex) for _ in range(2))
    for private in (scope, next_scope):
        directory = native_host_save.directory(private)
        directory.mkdir(parents=True, exist_ok=False)
        assert native_host_save.directory(private) == directory
    slot = native_host_save.slot_path(scope, GENERATION)
    with slot.open("xb") as output:
        output.write(checkpoint)
    record = {"slot": GENERATION, "map": OBSERVATORY, "sha256": CHECKPOINT_SHA256, "size": CHECKPOINT_SIZE}
    native_host_save.verify_record(scope, record)
    expected_saves = {**before, slot.relative_to(saved).as_posix(): CHECKPOINT_SHA256}

    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as reservation:
        reservation.bind(("127.0.0.1", 0))
        port = reservation.getsockname()[1]
    assert port != STOCK_PORT
    for candidate in (port, STOCK_PORT):
        assert not udp_ownership.owns_udp_port(engine.pid, candidate), candidate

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
        raise AssertionError("The ordinary Lua command lane opened in the native host fixture")
    try:
        async with asyncio.timeout(timeout):
            while (lane := LocalBridge.connect_native_title(boot.image)) is None:
                await asyncio.sleep(.025)
    except TimeoutError as failure:
        raise RuntimeError("The native title command lane did not reopen after stock scope verification") from failure
    game.local_bridge = lane
    receipts = {}
    last_receipt = 0

    async def command(label, action, *arguments, expected="accepted", allow_not_submitted=False):
        nonlocal last_receipt
        progress = game.directory / "native-title-host-resume-progress.json"
        runtime.write_json(progress, {"step": label, "stage": "submit", "port": port, "receipts": receipts})
        request = uuid.uuid4().hex
        payload = ("\t".join((request, action, *arguments)) + "\n").encode("ascii")
        try:
            raw = await lane.command(payload, timeout)
        except LocalCommandNotSubmitted:
            if not allow_not_submitted:
                raise
            receipts[label] = {"result": "not_submitted"}
            runtime.write_json(progress, {"step": label, "stage": "refused", "port": port, "receipts": receipts})
            return last_receipt
        frame = game._parse_status(raw, cache=False)
        assert frame is not None and frame["sequence"] > last_receipt, raw
        ack = frame.get("ack", {})
        assert (ack.get("id"), ack.get("result")) == (request, expected), raw
        last_receipt = frame["sequence"]
        receipts[label] = {"sequence": last_receipt, "result": ack["result"], "message": ack["message"]}
        runtime.write_json(progress, {"step": label, "stage": "received", "port": port, "receipts": receipts})
        return last_receipt

    async def idle(expected_scope, sequence=0, identity=None):
        def ready(frame):
            title = _isolated_stock_title(frame, saved)
            return (title and title[0] >= sequence and (identity is None or title[1] == identity)
                    and "save_scope" in frame and frame["save_scope"] == expected_scope)

        frame = await game.wait_for(ready, timeout=timeout, interval=.025)
        assert game.status_source == "memory"
        return _isolated_stock_title(frame, saved)

    def hosted(frame):
        return (frame.get("sequence", 0) > receipts["resume"]["sequence"]
                and (frame.get("mode"), frame.get("state"), frame.get("map"), frame.get("save_scope"),
                     frame.get("remote_clients"), frame.get("server_connection"))
                == ("host", "hosting", OBSERVATORY, scope.id, 0, False))

    try:
        baseline, identity = await idle(None)
        last_receipt = baseline
        selected = await command("select", "native-save-scope-select", scope.id)
        await idle(scope.id, selected, identity)

        for label, scope_id, generation, map_name, requested_port, may_refuse_submit in (
            ("wrong_scope", next_scope.id, GENERATION, OBSERVATORY, str(port), False),
            ("missing_generation", scope.id, native_host_save.new_slot(), OBSERVATORY, str(port), False),
            ("missing_map", scope.id, GENERATION, "/Game/Classes/Maps/CoopMissingProofMap", str(port), False),
            ("invalid_port", scope.id, GENERATION, OBSERVATORY, "0", True),
        ):
            sequence = await command(label, "native-host-resume", scope_id, generation, map_name, requested_port,
                                     expected="error", allow_not_submitted=may_refuse_submit)
            await idle(scope.id, sequence, identity)
            assert not udp_ownership.owns_udp_port(engine.pid, port)
            assert save_hashes() == expected_saves

        await command("resume", "native-host-resume", scope.id, GENERATION, OBSERVATORY, str(port))
        try:
            page = await game.wait_for(hosted, timeout=timeout, interval=.025)
        except TimeoutError as failure:
            raise RuntimeError(f"Native host did not become ready after LoadMap: {lane.read_status()}") from failure
        raw = lane.read_status()
        assert raw and game.status_source == "memory"
        current = game._parse_status(raw, cache=False)
        assert current is not None and current["sequence"] >= page["sequence"] and hosted(current), raw
        host_rows = [row.split("\t") for row in raw.splitlines() if row.startswith("native-host-resume\t")]
        assert len(host_rows) == 1 and len(host_rows[0]) == 6, raw
        _, host_scope, generation, host_map, listener, pawn = host_rows[0]
        assert (host_scope, generation, host_map, listener) == (scope.id, GENERATION, OBSERVATORY, str(port)), raw
        assert pawn.startswith(f"Player_FP_C {OBSERVATORY}.") and ":PersistentLevel." in pawn, raw
        assert startup.read() is None, "The old title readiness publication survived host travel"
        udp_ownership.verify_loopback_socket(engine.pid, port)
        assert not udp_ownership.owns_udp_port(engine.pid, STOCK_PORT)
        host = {"sequence": current["sequence"], "map": host_map, "scope": host_scope,
                "generation": generation, "pawn": pawn, "loopback_port": port}

        wrong_leave = await command("wrong_leave", "native-host-leave", next_scope.id, expected="error")
        await game.wait_for(lambda frame: hosted(frame) and frame["sequence"] >= wrong_leave,
                            timeout=timeout, interval=.025)
        udp_ownership.verify_loopback_socket(engine.pid, port)
        left = await command("leave", "native-host-leave", scope.id)
        returned, return_identity = await idle(None, left + 1)
        async with asyncio.timeout(timeout):
            while udp_ownership.owns_udp_port(engine.pid, port):
                await asyncio.sleep(.025)
        final_startup = await wait_startup(initial_startup)

        selected_again = await command("select_after_leave", "native-save-scope-select", next_scope.id)
        await idle(next_scope.id, selected_again, return_identity)
        released_again = await command("release_after_leave", "native-save-scope-release", next_scope.id)
        await idle(None, released_again, return_identity)
        assert_private_saved_tree(profile)
        assert save_hashes() == expected_saves, "Native host resume or title recovery changed the copied saves"
        assert runtime._file_sha256(source) == CHECKPOINT_SHA256
    finally:
        game.local_bridge = None
        lane.close()

    return {"verified": True, "pid": engine.pid, "host": host, "source_sha256": CHECKPOINT_SHA256,
            "initial_startup_sequence": initial_startup, "final_startup_sequence": final_startup,
            "title_return_sequence": returned, "receipts": receipts, "private_listener_closed": True,
            "copied_saves_unchanged": True, "same_native_lane_reused": True}
