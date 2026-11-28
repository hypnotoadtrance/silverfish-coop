"""Exercise the ordinary native Host creator twice in one Lua-disabled game."""

import asyncio
from hashlib import file_digest
import os
import re
import socket
import stat
import uuid

from tools.silverfish import native_host_save, native_title_entry, runtime, udp_ownership
from tools.silverfish.embedded_engine import EmbeddedEngine, _current_startup, assert_private_saved_tree, select_save_scope
from tools.silverfish.local_bridge import NativeTitleStartup
from tools.silverfish.title_handoff import _isolated_stock_title
from tools.silverfish.travel import OBSERVATORY


RESULT = "native-resident-host-creator-no-lua.json"
EDITOR = "/Game/Classes/Maps/CharacterSelect_Map_P"
TUTORIAL = "/Game/Classes/Maps/Maps_Dungeons/Tut_Dock_P"
OPEN = "native-resident-host-creator-open"
CONTROL = "native-resident-host-creator-fixture"
RELEASE = "native-resident-host-release"


def _workspace(title):
    mailbox = title.bridge.directory
    if (len(mailbox.parents) <= 5 or not all(os.environ.get(name) == "1" for name in (
            "SILVERFISH_COOP_HEADLESS", "SILVERFISH_COOP_TITLE_FIXTURES", "SILVERFISH_COOP_NATIVE_HOST_STATUS",
            "SILVERFISH_COOP_NATIVE_TITLE_MENU"))):
        raise ValueError("The ordinary Host creator fixture requires isolated native title mode")
    work = mailbox.parents[4]
    if (work.name not in {"ordinary-host-cold", "ordinary-host-creator-cold"}
            or not re.fullmatch(r"ordinary-host-(?:creator-)?[0-9a-f]{8}", work.parent.name)
            or work.resolve(strict=True) != work or mailbox.resolve(strict=True) != mailbox
            or mailbox.parents[2].parent != work / "titles" or title.profile != mailbox.parents[2] / "game-user"
            or title.bridge.local_bridge is not None or _current_startup(()).pid != title.pid):
        raise ValueError("The ordinary Host creator fixture escaped its isolated workspace")
    return work


def _first_save(scope, slot, area):
    directory = native_host_save.directory(scope)
    path = directory / f"{slot}.sav"
    assert path.resolve(strict=True) == path and stat.S_ISREG(path.lstat().st_mode), path
    with path.open("rb") as stream:
        size = os.fstat(stream.fileno()).st_size
        assert size >= 16 and stream.read(4) == b"GVAS", path
        stream.seek(0)
        digest = file_digest(stream, "sha256").hexdigest()
    return {"working_slot": slot, "map": area, "size": size, "sha256": digest}


async def verify(title, progress):
    work = _workspace(title)
    mailbox, saved = title.bridge.directory, title.profile / "Saved"
    save_root = saved / "SaveGames"
    assert_private_saved_tree(title.profile)

    def hashes():
        return {path.relative_to(save_root).as_posix(): runtime._file_sha256(path)
                for path in save_root.rglob("*.sav") if path.is_file()}

    before = hashes()
    assert "Config.sav" in before and len(before) >= 2, "The creator fixture requires private copied stock saves"
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as reservation:
        reservation.bind(("127.0.0.1", 0))
        port = reservation.getsockname()[1]
    assert port != 7777 and not udp_ownership.owns_udp_port(title.pid, port)
    assert not udp_ownership.owns_udp_port(title.pid, 7777)
    session = work / "campaigns" / "native-host-creator-proof"
    session.mkdir(parents=True, exist_ok=False)
    engine = EmbeddedEngine(title.pid, mailbox, saved, port, session_directory=session)
    bridge = engine.bridge
    startup = NativeTitleStartup.connect(_current_startup(()).image)
    assert startup is not None
    actions = []

    def ordinary(frame, scope):
        return (frame.get(runtime.NATIVE_RESIDENT_HOST_STATUS) is True and "save_scope" in frame
                and frame["save_scope"] == scope and bridge.status_source == "memory")

    async def idle(scope, after):
        return await bridge.wait_for(lambda frame: ordinary(frame, scope) and frame.get("sequence", 0) > after
                                     and _isolated_stock_title(frame, saved), timeout=22)

    async def native_modes(identity):
        async with asyncio.timeout(10):
            while True:
                raw = startup.read()
                if raw:
                    frame = native_title_entry.parse_native_startup(*raw)
                    report = _isolated_stock_title(frame, saved)
                    menu = frame.get(native_title_entry.MENU_KEY, {})
                    if report and report[1] == identity and menu.get("page") == "modes":
                        assert menu.get("focus") == "singleplayer" and set(menu.get("actions", ())) == {
                            "singleplayer", "multiplayer", "quit"}, menu
                        return report[0]
                await asyncio.sleep(.05)

    async def execute(action, scope, *args, expected=None):
        reply = await bridge.command(action, scope, *args, timeout=15)
        assert reply["save_scope"] == (None if action == RELEASE else scope) and reply["ack"]["result"] == "accepted", reply
        message = reply["ack"]["message"]
        assert expected is None or message == expected, (action, args, expected, reply)
        actions.append({"action": action, "arguments": args, "scope": scope, "sequence": reply["sequence"], "message": message})
        return reply["sequence"]

    async def creator_state(scope, slot, expected, after=0, *, editor=False):
        def current(frame):
            if not ordinary(frame, scope) or frame.get("sequence", 0) <= after:
                return False
            creator = frame.get("native_stock_creator", {})
            if creator.get("working_slot") != slot:
                return False
            assert creator.get("state") != "failed", frame
            return creator.get("state") == expected and (not editor or frame.get("map") == EDITOR)

        try:
            return await bridge.wait_for(current, timeout=35)
        except TimeoutError as failure:
            latest = bridge.snapshot() or {}
            status = {key: latest.get(key) for key in (
                "state", "map", "save_scope", "native_stock_creator", "diagnostic")}
            if not latest:
                status["decode_error"] = bridge.status_error
                status["frame"] = getattr(bridge, "_status_text", None)
            raise AssertionError(f"Expected Creator {expected}: {status}") from failure

    async def open_editor(scope, slot):
        opened = await execute(OPEN, scope, slot, str(port))
        mounted = await creator_state(scope, slot, "creating", opened, editor=True)
        assert not udp_ownership.owns_udp_port(title.pid, port) and not udp_ownership.owns_udp_port(title.pid, 7777)
        async with asyncio.timeout(10):
            while True:
                try:
                    await execute(CONTROL, scope, "observe", expected="page=0")
                    break
                except RuntimeError as refusal:
                    if str(refusal) != "stock_creator_menu_unavailable":
                        raise
                await asyncio.sleep(.05)
        assert hashes() == before, "The stock editor wrote a save before confirmation"
        return mounted["sequence"]

    try:
        progress["step"] = "attach"
        await engine.observe_title()
        initial = bridge.snapshot()
        stock = _isolated_stock_title(initial, saved)
        assert ordinary(initial, None) and stock, initial
        initial_menu = await native_modes(stock[1])
        assert bridge.resident_host_native_status and not bridge.resident_guest_native_status
        engine.attach_local_bridge()
        assert bridge.local_bridge is not None

        cancelled, selected = (native_host_save.SaveScope(title.profile, uuid.uuid4().hex) for _ in range(2))
        cancelled_slot, working_slot = (f"SFCoopLive_{uuid.uuid4().hex}" for _ in range(2))
        progress["step"] = "cancel"
        # The first attempt keeps the same ordinary command attachment. It never becomes a host lease.
        await select_save_scope(bridge, cancelled)
        first_editor = await open_editor(cancelled.id, cancelled_slot)
        requested = await execute(CONTROL, cancelled.id, "cancel", expected="stock_back_invoked")
        cancelled_title = await creator_state(cancelled.id, cancelled_slot, "cancelled", requested)
        assert _isolated_stock_title(cancelled_title, saved), cancelled_title
        released = await execute(RELEASE, cancelled.id)
        clean_title = await idle(None, released)
        assert hashes() == before and not list(native_host_save.directory(cancelled).glob("*.sav")), "Cancel wrote a save"

        progress["step"] = "create"
        await engine.select_save_scope(selected)
        second_editor = await open_editor(selected.id, working_slot)
        assert second_editor > clean_title["sequence"] > first_editor
        for action, expected in (("preset", "page=4"), ("next", "page=3")):
            progress["step"] = f"create-{action}"
            await execute(CONTROL, selected.id, action, expected=expected)
        assert hashes() == before, "Stock preset selection wrote a save"
        progress["step"] = "create-confirm"
        finished = await execute(CONTROL, selected.id, "finish", expected="stock_finish_invoked")

        progress["step"] = "first-save"
        hosted = await creator_state(selected.id, working_slot, "verified", finished)
        area = hosted["map"]
        assert area in {TUTORIAL, OBSERVATORY} and hosted["native_stock_creator"]["map"] == area, hosted
        assert (hosted["state"], hosted["mode"], hosted["remote_clients"], hosted["server_connection"]) == (
            "hosting", "host", 0, False), hosted
        local = hosted["pawns"]["local"]
        assert local["name"].startswith(f"Player_FP_C {area}.") and ":PersistentLevel." in local["name"], local
        assert local["controller"].startswith(f"PlayerControler_FP_C {area}.")
        engine.record_initial_host_world(area, hosted)
        udp_ownership.verify_loopback_socket(title.pid, port)
        assert not udp_ownership.owns_udp_port(title.pid, 7777)
        first_save = _first_save(selected, working_slot, area)
        relative = (native_host_save.directory(selected) / f"{working_slot}.sav").relative_to(save_root).as_posix()
        expected_saves = {**before, relative: first_save["sha256"]}
        assert hashes() == expected_saves, "Stock confirmation did not write exactly one scoped first save"

        progress["step"] = "return"
        returned = await engine.release()
        stock = _isolated_stock_title(returned, saved)
        assert ordinary(returned, None) and stock and returned["sequence"] > hosted["sequence"]
        returned_menu = await native_modes(stock[1])
        assert returned_menu > initial_menu
        assert engine.returncode == 0 and bridge.local_bridge is None
        async with asyncio.timeout(6):
            while udp_ownership.owns_udp_port(title.pid, port):
                await asyncio.sleep(.025)
        assert_private_saved_tree(title.profile)
        assert hashes() == expected_saves, "Returning to Singleplayer changed the copied stock saves"
        absent = ("status.tsv", "status.tsv.tmp", "command.tsv", "command-reply.tsv", "title-handoff-session.tsv")
        assert not any(os.path.lexists(mailbox / name) for name in absent), "The native creator used a Lua bridge file"
    finally:
        if bridge.local_bridge is not None:
            bridge.local_bridge.close()

    return {"verified": True, "pid": title.pid, "ordinary_attachment": True, "actions": actions,
            "initial_native_menu_sequence": initial_menu, "returned_native_menu_sequence": returned_menu,
            "stock_cancel_scope": cancelled.id, "stock_cancel_title_sequence": cancelled_title["sequence"],
            "cancelled_without_save": True, "host_scope": selected.id, "stock_creator_editor_sequence": second_editor,
            "host_sequence": hosted["sequence"], "solo_title_sequence": returned["sequence"], "first_stock_save": first_save,
            "loopback_port": port, "private_listener_closed": True, "copied_saves_unchanged": True}


async def run_fixture(title):
    progress = {"step": "startup"}
    receipt = title.bridge.directory / RESULT
    try:
        result = await verify(title, progress)
    except Exception as failure:
        runtime.write_json(receipt, {"verified": False, "pid": title.pid, **progress,
                                     "error_type": type(failure).__name__, "error": str(failure)[:1200]})
        raise
    runtime.write_json(receipt, result)
