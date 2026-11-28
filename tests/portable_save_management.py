"""Exercise save management with the installed stock title buttons."""

import asyncio
import uuid

from live_stock_creator_smoke import creator_action
from live_unified_title_smoke import offered, start_pair
from tools.silverfish import native_host_save, title_host_campaigns
from tools.silverfish.campaign import CampaignStore, DELETED
from tools.silverfish.steam_session import _avatar_hex


def with_test_profile_photo(source):
    """Pass a Steam-sized image through the real title texture importer in isolated runs."""
    image = _avatar_hex(bytes((250, 180, 30, 255)) * 1024)
    marker = "    local first = spec.note and 126 or 66\n"
    assert source.count(marker) == 1
    source = source.replace(marker, f'''
    local test_photo = spec.title == "Manage Characters" and spec.rows[1][1].detail and "{image}"
    if test_photo then spec.rows[1][1].photo = test_photo end
{marker}''')
    marker = "        widget:SetVisibility(4)\n"
    assert source.count(marker) == 1
    return source.replace(marker, "        assert(not test_photo or valid(view.photos[test_photo]), \"stock_avatar_import_failed\")\n" + marker)


def defer_first_character_response(source):
    anchor = "local function response(state)\n"
    assert source.count(anchor) == 1
    return source.replace(anchor, """local function response(state)
    if not state.fixture_deferred and state.pending.action == "characters" then
        state.fixture_deferred = state.pending.id
    end
    if state.pending.id == state.fixture_deferred then return end
""")


async def verify_save_management(host, guest, *, native_save_lifecycle=False):
    async def title_control(seat, action, name):
        unavailable = "title_panel_fixture_focus_unavailable" if action == "focus" else "title_panel_fixture_button_unavailable"
        command = "native-title-focus-fixture" if action == "focus" else "native-title-button-fixture"
        async with asyncio.timeout(8):
            while True:
                try:
                    reply = await seat.bridge.command(command, name, timeout=3)
                except RuntimeError as error:
                    if str(error) != unavailable:
                        raise
                    await asyncio.sleep(.1)
                else:
                    assert reply["ack"]["result"] == "accepted", reply
                    if action == "click":
                        await seat.bridge.wait_for(lambda frame: frame["sequence"] > reply["sequence"])
                    return

    async def edit_stock_name(guest, join, name):
        await join("create-editor", name)
        await guest.bridge.wait_for(lambda row: row.get("native_guest_stock_creator", {}).get("state") == "creating")
        await creator_action(guest, "guestkit")
        assert await creator_action(guest, "guestrename") == "name entered"
        assert await creator_action(guest, "guestnext") == "page=3"
        await creator_action(guest, "finish")
        await offered(guest)

    async def verify_join_focus():
        await offered(guest)
        await title_control(guest, "click", "multiplayer")
        await title_control(guest, "click", "join")
        await title_control(guest, "focus", "address")
        await guest.bridge.command("native-title-join-form-fixture", "address", "127.0.0.1")
        await guest.bridge.command("native-title-join-form-fixture", "edit-port", "0")
        await title_control(guest, "click", "connect")
        await title_control(guest, "focus", "port")
        await title_control(guest, "click", "back")
        await title_control(guest, "focus", "join")
        await title_control(guest, "click", "modes")
        await title_control(guest, "focus", "multiplayer")

    await verify_join_focus()
    created = await start_pair(host, guest, "Management scout", create_character=edit_stock_name)
    campaign_id = uuid.UUID(created["campaign_id"]).hex
    character = created["character_id"]
    checkpoint = host.campaign / "save"
    profile = host.profile

    def read():
        return CampaignStore.read_existing(checkpoint,
            verify_checkpoint=lambda data: native_host_save.verify_checkpoint(profile, data))

    original = read()
    assert original["characters"][character]["name"] == "Changed in the editor"
    storage = native_host_save.checkpoint_profile(profile, original)
    host_slot = native_host_save.slot_path(storage, original["world"]["native_host_save"]["slot"])
    guest_slot = native_host_save.slot_path(storage, original["characters"][character]["state"]["native_guest_save"]["slot"])
    host_bytes = host_slot.read_bytes()
    async def click(name):
        await title_control(host, "click", name)

    async def focused(name):
        await title_control(host, "focus", name)

    async def saved_after(revision):
        async with asyncio.timeout(12):
            while True:
                data = read()
                if data["revision"] == revision + 1:
                    return data
                await asyncio.sleep(.1)

    await click("multiplayer")
    await focused("host")
    await click("host")
    await click("new")
    await focused("campaign")
    await click("network")
    await focused("direct")
    await click("back")
    await focused("network")
    await click("back")
    await focused("new")
    await click("manage")
    await click("save:" + campaign_id)
    await click("characters")
    await focused("back")
    async with asyncio.timeout(8):
        while True:
            try:
                response = (host.bridge.directory / title_host_campaigns.RESPONSE).read_text(encoding="utf-8")
            except FileNotFoundError:
                response = ""
            if f"\n{character}\t" in response:
                break
            await asyncio.sleep(.1)
    await click("back")
    await focused("characters")
    await click("characters")
    await click("character:" + character)
    await click("back")
    await focused("character:" + character)
    await click("character:" + character)
    await click("delete-character")
    await focused("back")
    assert not (host.bridge.directory / title_host_campaigns.REQUEST).exists()
    assert read()["revision"] == original["revision"]
    await click("back")
    await focused("back")
    await click("delete-character")
    await click("confirm")
    deleted_character = await saved_after(original["revision"])
    assert deleted_character["characters"][character]["state"] == {DELETED: True}
    assert host_slot.read_bytes() == host_bytes and not guest_slot.exists()
    assert b"Management scout" not in (checkpoint / "campaign.previous.json").read_bytes()

    await focused("back")
    await click("back")
    await focused("characters")
    await click("back")
    await focused("save:" + campaign_id)
    await click("back")
    await focused("manage")
    await click("back")
    expected_host_save = deleted_character["world"]["native_host_save"]

    async def check_typed_resume(host, _guest, _pawn):
        from live_same_process_save_smoke import verify_typed_host_restore

        assert host_slot.read_bytes() == host_bytes
        restored = await verify_typed_host_restore(host, campaign_id, expected_host_save)
        assert restored["listen"]["count"] == 2, restored
        return {"typed_host_restore": restored}

    reopened = await start_pair(host, guest, "Replacement scout", load_existing=True,
                                on_join=check_typed_resume if native_save_lifecycle else None)
    assert reopened["campaign_id"] == created["campaign_id"] and reopened["character_id"] != character
    assert reopened["host_pid"] == created["host_pid"] and reopened["guest_pid"] == created["guest_pid"]

    await click("multiplayer")
    await click("host")
    await click("manage")
    await click("save:" + campaign_id)
    await click("delete-save")
    await focused("back")
    assert read()["revision"] == reopened["revision"]
    await click("confirm")
    async with asyncio.timeout(8):
        while True:
            try:
                catalog = (host.bridge.directory / title_host_campaigns.FILE).read_text(encoding="utf-8")
            except FileNotFoundError:
                catalog = ""
            if catalog and campaign_id not in catalog:
                break
            await asyncio.sleep(.1)
    assert not (checkpoint / "campaign.json").exists()
    assert not (checkpoint / "campaign.previous.json").exists()
    assert not list(native_host_save.directory(storage).glob("*.sav"))
    await click("back")
    await focused("manage")
    await click("browse")
    try:
        await host.bridge.command("native-title-button-fixture", "load:" + host.campaign.name)
    except RuntimeError as error:
        assert str(error) == "title_panel_fixture_button_unavailable", error
    else:
        raise AssertionError("A deleted co-op save was still offered for loading")

    await click("back")
    await click("manage")
    remaining = catalog.splitlines()[1:]
    await focused("save:" + remaining[0].split("\t")[3] if remaining else "back")
    await click("back")
    await click("back")
    await click("modes")
    return {"created": created, "reopened": reopened, "campaign_files_erased": True,
            "guest_slot_erased": True, "confirmation_cancelled": True, "title_focus_verified": True,
            "invalid_join_port_focused": True,
            "pending_character_lookup_cancelled": True,
            "remaining_campaign_count": len(remaining),
            "revisions": [original["revision"], deleted_character["revision"], reopened["revision"]]}
