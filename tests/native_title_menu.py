"""Exercise the native title menu in the existing isolated Lua-disabled boot."""

import asyncio
import os
import uuid

from tools.silverfish import native_title_entry, runtime
from tools.silverfish.embedded_engine import _current_startup, assert_private_saved_tree
from tools.silverfish.local_bridge import LocalBridge, LocalCommandNotSubmitted, NativeTitleStartup
from tools.silverfish.title_handoff import _isolated_stock_title


ACTION = "native-title-menu-fixture"
ROW = "native-title-menu"
PAGES = {"modes", "singleplayer", "multiplayer", "handoff", "scripted"}


def _menu(raw):
    rows = [line.split("\t") for line in raw.splitlines() if line.startswith(ROW + "\t")]
    if len(rows) == 1 and rows[0][1:2] == ["unavailable"]:
        raise AssertionError(f"Native title menu failed to mount: {rows[0][-1]}")
    assert len(rows) == 1 and len(rows[0]) == 4, rows
    _, page, focus, keys = rows[0]
    controls = () if keys == "-" else tuple(keys.split(","))
    assert page in PAGES and all(controls) and len(set(controls)) == len(controls), rows
    assert focus == "-" or focus in controls, rows
    return {"page": page, "focus": None if focus == "-" else focus, "keys": controls}


def _stock(raw):
    rows = [line.split("\t") for line in raw.splitlines() if line.startswith("native-title-menu-stock\t")]
    assert len(rows) == 1 and len(rows[0]) == 3 and all(value in {"0", "1"} for value in rows[0][1:]), rows
    return {"visible": rows[0][1] == "1", "continue": rows[0][2] == "1"}


async def verify_native_title_menu(engine, *, timeout=12):
    """Call before a session attaches to the cold private title command lane."""
    boot = _current_startup(())
    assert boot.pid == engine.pid
    assert all(os.environ.get(name) == "1" for name in (
        "SILVERFISH_COOP_HEADLESS", "SILVERFISH_COOP_TITLE_FIXTURES", "SILVERFISH_COOP_NATIVE_TITLE_MENU"))
    game, profile = engine.bridge, engine.profile
    saved = profile / "Saved"
    case = game.directory.parents[4]
    assert case.name == "native-title-cold" and profile.is_relative_to(case) and game.local_bridge is None
    assert_private_saved_tree(profile)

    def save_hashes():
        return {path.relative_to(saved).as_posix(): runtime._file_sha256(path)
                for path in (saved / "SaveGames").rglob("*.sav") if path.is_file()}

    before = save_hashes()
    assert any(not name.endswith("/Config.sav") for name in before), "The title test requires a copied stock campaign"
    startup = NativeTitleStartup.connect(boot.image)
    assert startup is not None, "Native independent title status is unavailable"

    async def startup_sample(*, after=0, page=None):
        async with asyncio.timeout(timeout):
            while True:
                raw = startup.read()
                if raw:
                    stock = _isolated_stock_title(native_title_entry.parse_native_startup(*raw), saved)
                    if stock and stock[0] > after:
                        menu = _menu(raw[1])
                        if page is None or menu["page"] == page:
                            return (*stock, menu)
                await asyncio.sleep(.025)

    initial_sequence, identity, initial_menu = await startup_sample()
    assert initial_menu == {"page": "modes", "focus": "singleplayer",
                            "keys": ("singleplayer", "multiplayer", "quit")}, initial_menu
    ordinary = LocalBridge.connect(boot.image)
    if ordinary is not None:
        ordinary.close()
        raise AssertionError("The ordinary command lane opened in the Lua-disabled menu fixture")

    async with asyncio.timeout(timeout):
        while (lane := LocalBridge.connect_native_title(boot.image)) is None:
            await asyncio.sleep(.025)
    game.local_bridge = lane
    receipts = {}
    last_sequence = 0

    def title_frame(raw):
        frame = game._parse_status(raw, cache=False)
        title = _isolated_stock_title(frame, saved)
        assert title and title[1] == identity and frame.get("save_scope", False) is None, raw
        return frame, _menu(raw)

    async def published(page, *, focus=None, keys=()):
        current = None
        try:
            async with asyncio.timeout(timeout):
                while True:
                    raw = lane.read_status()
                    if raw and ROW + "\t" in raw:
                        frame, current = title_frame(raw)
                        if (frame["sequence"] >= last_sequence and current["page"] == page
                                and (focus is None or current["focus"] == focus) and set(keys) <= set(current["keys"])):
                            return current
                    await asyncio.sleep(.025)
        except TimeoutError as error:
            raise AssertionError(f"Expected native title page {page}, focus {focus} and keys {keys}: {current}") from error

    async def command(label, *fields, expected="accepted", allow_not_submitted=False):
        nonlocal last_sequence
        request = uuid.uuid4().hex
        payload = ("\t".join((request, ACTION, *fields)) + "\n").encode("ascii")
        try:
            raw = await lane.command(payload, timeout)
        except LocalCommandNotSubmitted:
            if not allow_not_submitted:
                raise
            receipts[label] = {"result": "not_submitted"}
            return
        frame, menu = title_frame(raw)
        ack = frame.get("ack", {})
        assert (ack.get("id"), ack.get("result")) == (request, expected) and frame["sequence"] > last_sequence, raw
        last_sequence = frame["sequence"]
        receipts[label] = {"sequence": last_sequence, "result": expected, "message": ack["message"], **menu}
        if fields == ("observe",):
            receipts[label]["stock"] = _stock(raw)

    try:
        duplicate = LocalBridge.connect_native_title(boot.image)
        if duplicate is not None:
            duplicate.close()
            raise AssertionError("Two owners attached to the private native title lane")
        await published("modes", keys=("singleplayer", "multiplayer", "quit"))
        await command("observe_modes", "observe")
        baseline_stock = receipts["observe_modes"]["stock"]
        assert not baseline_stock["visible"], baseline_stock
        await command("unknown_button", "click", "unknown", expected="error", allow_not_submitted=True)
        await published("modes", keys=("singleplayer", "multiplayer", "quit"))
        await command("click_multiplayer", "click", "multiplayer")
        await published("multiplayer", focus="modes", keys=("modes",))
        await command("install_disconnected_offer", "offer")
        await published("multiplayer", focus="host", keys=("host", "join", "modes"))
        await command("focus_back", "focus", "modes")
        await published("multiplayer", focus="modes")
        await command("activate_back", "activate")
        await published("modes", keys=("singleplayer", "multiplayer", "quit"))
        await command("focus_singleplayer", "focus", "singleplayer")
        await published("modes", focus="singleplayer")
        await command("activate_singleplayer", "activate")
        await published("singleplayer", keys=("modes",))
        await command("observe_restored_stock", "observe")
        restored_stock = receipts["observe_restored_stock"]["stock"]
        assert restored_stock == {"visible": True, "continue": True}, restored_stock
        returned_sequence, returned_identity, returned = await startup_sample(after=initial_sequence, page="singleplayer")
        assert returned_identity == identity
        assert_private_saved_tree(profile)
        assert save_hashes() == before, "Stock Singleplayer restoration changed the copied saves"
    finally:
        game.local_bridge = None
        lane.close()

    return {"verified": True, "pid": engine.pid, "first_observed_native_sample": initial_sequence,
            "stock_title_identity": identity, "returned_native_sample": returned_sequence,
            "initial_menu": initial_menu, "restored_menu": returned, "receipts": receipts,
            "ordinary_attach_refused": True, "duplicate_attach_refused": True, "copied_saves_unchanged": True}
