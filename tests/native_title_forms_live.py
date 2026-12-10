"""Exercise the normal title supervisor through stock widgets in one private boot."""

import asyncio
import os
import time
import uuid

from tools.silverfish import native_title_entry, runtime
from tools.silverfish.embedded_engine import _current_startup, assert_private_saved_tree
from tools.silverfish.join_admission import JoinRefused
from tools.silverfish.native_title_forms import NativeTitleForms, NativeTitleFormWire
from tools.silverfish.steam_session import _avatar_hex
from tools.silverfish.steam_transport import PublicLobby, SteamLobbyChanged, SteamRoute
from tools.silverfish.title_handoff import HostDefaults
from tools.silverfish.title_host_campaigns import CampaignEntry
from tools.silverfish.title_host_forms import HostForms
from tools.silverfish.title_join_settings import NativeJoinCatalog, _DraftError
from tools.silverfish.title_session import SessionPlan, TitleSession


CHARACTER = "0be6c472-da34-4420-9370-d09f159cf93e"
CAMPAIGN = "29b8bc6c-8130-4746-bb33-5169c586abb0"
DRAFT = "74e90140f83e451b8c877688740c8a23"
STEAM_DRAFT = "f9a8352efd6a4b9cab86c753a7092371"
FINGERPRINT = "a" * 64
STEAM_ACCOUNT = "76561198000000002"
AVATAR = _avatar_hex(bytes((72, 152, 218, 255)) * 1024)


class Catalog:
    def __init__(self):
        self.generation = None
        self.requests = []
        self.hold_port = None
        self.cancelled_reads = []
        self.delay_portrait = False
        self.portrait_ready = False

    def begin_native(self, generation):
        self.generation = generation

    def disarm_native(self):
        self.generation = None

    async def connect_native(self, generation, address, port, password, fingerprint):
        assert generation == self.generation
        assert address == "127.0.0.1"
        assert (port, fingerprint) in (("31959", None), ("31960", FINGERPRINT), ("31962", FINGERPRINT))
        if self.hold_port == port:
            self.hold_port = None
            try:
                await asyncio.Future()
            finally:
                self.cancelled_reads.append(port)
        self.requests.append((address, port, fingerprint is not None))
        if port == "31962":
            if password != "fixture-only-password":
                raise _DraftError("direct_wrong_password" if password else "direct_password_required")
        else:
            assert password == ""
        draft = STEAM_DRAFT if fingerprint else DRAFT
        if fingerprint and self.delay_portrait:
            return NativeJoinCatalog(draft, ((CHARACTER, "Guest Example"),), "Fixture Steam User", "-", True)
        return NativeJoinCatalog(draft, ((CHARACTER, "Guest Example"),), "Fixture Steam User", AVATAR if fingerprint else "")

    def native_creator_image(self, generation, import_id):
        return AVATAR if generation == self.generation and import_id == STEAM_DRAFT and self.portrait_ready else "-"


class Steam:
    version = "fixture-build"

    def __init__(self):
        self.invited = False
        self.route = None
        self.cancelled = []
        self.public_available = True
        self.searches = 0

    def poll_invite(self):
        return self.invited

    async def public_lobbies(self):
        self.searches += 1
        open_lobbies = (PublicLobby(11, "Fixture Public Host", "fixture-build", True, 99, FINGERPRINT),) if self.public_available else ()
        return (*open_lobbies, PublicLobby(12, "Other Build", "other-build", False, 100, FINGERPRINT),
                PublicLobby(14, "Protected Host", "fixture-build", True, 99, FINGERPRINT))

    async def open_lobby(self, lobby):
        assert lobby in (11, 14) and self.route is None
        self.route = SteamRoute(lobby, 99, "127.0.0.1", 31962 if lobby == 14 else 31960, FINGERPRINT)
        return self.route

    async def take_invite(self):
        assert self.invited and self.route is None
        self.invited = False
        self.route = SteamRoute(13, 99, "127.0.0.1", 31960, FINGERPRINT)
        return self.route

    def route_available(self, route):
        return self.route is route and (route.lobby != 11 or self.public_available)

    def route_recoverable(self, route):
        return self.route_available(route)

    async def cancel_title_route(self, route):
        assert self.route is route
        self.cancelled.append(route.lobby)
        self.route = None


async def verify(engine, progress):
    from ._native_title_live_pair_actor_fixture import Actor

    boot = _current_startup(())
    assert boot.pid == engine.pid
    assert all(os.environ.get(name) == "1" for name in (
        "SILVERFISH_COOP_HEADLESS", "SILVERFISH_COOP_TITLE_FIXTURES", "SILVERFISH_COOP_NATIVE_TITLE_FORMS"))
    bridge, profile = engine.bridge, engine.profile
    saved = profile / "Saved"
    assert bridge.directory.parents[4].name == "native-title-forms-cold"
    assert profile.is_relative_to(bridge.directory.parents[4])
    assert_private_saved_tree(profile)

    def hashes():
        return {path.relative_to(saved).as_posix(): runtime._file_sha256(path)
                for path in (saved / "SaveGames").rglob("*.sav") if path.is_file()}

    before = hashes()
    assert "SaveGames/Config.sav" in before and len(before) >= 2
    campaigns = [CampaignEntry("FixtureCampaign", "Observatory", "2026-11-28",
                               192827, CAMPAIGN, 4)]
    deleted = []

    def manage(entry, action, character):
        assert entry == campaigns[0]
        if action == "characters":
            assert character is None
            return [] if deleted else [(CHARACTER, "Guest Example", "Fixture Steam User", STEAM_ACCOUNT)]
        assert action == "delete-character" and character == CHARACTER
        deleted.append((action, character))

    requests = []
    ready = asyncio.Event()

    def resolve(claim):
        if claim.action == "host":
            assert claim.host_settings == ("NativeFormsTest", "127.0.0.1", "31959")
            assert claim.stock_creator and not claim.stock_resume and claim.friendly_fire
            assert claim.direct_password == "fixture-only-password"
            requests.append({"role": "host", "campaign": claim.host_settings[0], "creator": True, "password_transferred": True})
            raise ValueError("The fixture validated the host choice")
        draft, profile, character = claim.join_settings
        assert draft in {DRAFT, STEAM_DRAFT} and profile == "" and character == CHARACTER
        requests.append({"role": "join", "character_selected": True, "steam": draft == STEAM_DRAFT})
        status = {}

        async def refuse():
            # Use the stock title handoff and substitute the authenticated join result.
            now = time.time()
            status.update(schema=1, generation=uuid.uuid4().hex, pid=os.getpid(), role="client",
                          started_unix=now, updated_unix=now, active=False, state="failed", cleanup_failed=False)
            if draft == STEAM_DRAFT:
                raise SteamLobbyChanged()
            raise JoinRefused("wipe_in_progress")

        return SessionPlan(refuse, lambda: status, lambda _: False)

    async def never_start():
        raise AssertionError("The fixture must stop at the resident plan boundary")

    dummy = SessionPlan(never_start, lambda: {}, lambda _: False, resolve_claim=resolve)
    defaults = HostDefaults("FixtureCampaign", "127.0.0.1", 7777)

    show_manage_portrait = asyncio.Event()

    async def profile_avatars(accounts):
        assert accounts == {STEAM_ACCOUNT}
        await show_manage_portrait.wait()
        return {STEAM_ACCOUNT: AVATAR}

    host = HostForms(defaults, lambda: tuple(campaigns), manage, profile_avatars=profile_avatars)
    catalogue = Catalog()
    steam = Steam()
    wire = NativeTitleFormWire.connect(boot.image)
    assert wire is not None and wire.lease
    forms = NativeTitleForms(wire, engine.read_native_title, saved, host=host, settings=catalogue, steam=steam)
    owner = TitleSession(bridge, {"host": dummy, "join": dummy}, title_saved_directory=saved,
                         on_title_ready=ready.set, resident=True, host_defaults=defaults, native_forms=forms)
    controls = Actor(engine, forms, owner, None, boot, {"title_inputs": []})
    task = asyncio.create_task(owner.run())
    visited = []

    async def wait_menu(page, *, keys=(), focus=None, after=0):
        current = None
        try:
            async with asyncio.timeout(12):
                while True:
                    if task.done():
                        await task
                        raise AssertionError("The native title supervisor exited")
                    raw = engine.read_native_title()
                    if raw and raw[0] > after and wire.action(wire.lease) is None:
                        frame = native_title_entry.parse_native_startup(*raw)
                        current = frame.get(native_title_entry.MENU_KEY)
                        if (current and current.get("name", current["page"]) == page
                                and set(keys) <= set(current["actions"])
                                and (focus is None or current["focus"] == focus)):
                            visited.append(page)
                            return current
                    await asyncio.sleep(.04)
        except TimeoutError as error:
            raise AssertionError(f"Expected title page {page}, observed {current}") from error

    async def click(key, page, **options):
        raw = engine.read_native_title()
        await controls.input("click", key)
        return await wait_menu(page, after=raw[0] if raw else 0, **options)

    try:
        await asyncio.wait_for(ready.wait(), 15)
        await wait_menu("modes", focus="singleplayer")
        await click("multiplayer", "multiplayer", keys=("host", "join", "steam-public", "modes"))

        progress["step"] = "manage"
        await click("host", "host-menu", keys=("manage",))
        await click("manage", "host-manage", keys=("save-" + CAMPAIGN + "-0",))
        await click("save-" + CAMPAIGN + "-0", "host-save")
        character_key = "character-" + CHARACTER
        await click("characters", "host-characters", keys=(character_key,))
        assert not any(choice.avatar for choice in forms._page.choices)
        assert any(choice.key == character_key and choice.detail == "Created by Fixture Steam User"
                   for choice in forms._page.choices)
        await click(character_key, "host-character")
        await click("back", "host-characters", focus=character_key)
        show_manage_portrait.set()
        async with asyncio.timeout(3):
            while not any(choice.avatar == AVATAR for choice in forms._page.choices):
                await asyncio.sleep(.04)
        await controls.input("avatar", character_key)
        await wait_menu("host-characters", focus=character_key)
        await click(character_key, "host-character")
        confirmation = await click("delete-character", "host-confirm", focus="back")
        first = next(key for key in confirmation["actions"] if key != "back")
        await click("back", "host-character")
        assert not deleted
        confirmation = await click("delete-character", "host-confirm", focus="back")
        confirmed = next(key for key in confirmation["actions"] if key != "back")
        assert first != confirmed
        remaining = await click(confirmed, "host-characters")
        assert "character-" + CHARACTER not in remaining["actions"]
        assert deleted == [("delete-character", CHARACTER)]
        await click("back", "host-save")
        await click("back", "host-manage")
        await click("back", "host-menu")

        progress["step"] = "host"
        await click("new", "host-settings")
        await controls.input("set", "campaign", "NativeFormsTest")
        await controls.input("set", "port", "31959")
        await click("password-mode", "host-settings", focus="password-mode")
        await controls.input("set", "password", "fixture-only-password")
        await click("friendly-fire", "host-settings", focus="friendly-fire")
        await click("submit", "multiplayer-recovery", keys=("host", "join"), focus="host")
        assert requests and requests[-1]["role"] == "host", requests

        progress["step"] = "join"
        await click("join", "join-address", focus="address")
        await controls.input("set", "address", "127.0.0.1")
        await controls.input("set", "port", "31959")
        catalogue.hold_port = "31959"
        await click("connect", "multiplayer-loading", focus="cancel")
        await click("cancel", "multiplayer", keys=("host", "join"))
        assert catalogue.cancelled_reads == ["31959"] and not catalogue.requests
        await click("join", "join-address", focus="address")
        await controls.input("set", "address", "127.0.0.1")
        await controls.input("set", "port", "31959")
        await click("connect", "join-catalogue", keys=("character-" + CHARACTER,))
        await click("character-" + CHARACTER, "join-confirm")
        await click("confirm", "multiplayer-recovery", keys=("host", "join"), focus="join")
        assert requests and requests[-1]["role"] == "join" and len(requests) == 2, requests
        assert owner._last_failure["reason"] == "wipe_in_progress" and "after they respawn" in forms._page.note
        assert catalogue.requests == [("127.0.0.1", "31959", False)]

        progress["step"] = "steam"
        await click("steam-public", "join-steam-public", keys=("lobby-11", "lobby-12"))
        await click("lobby-12", "join-steam-public", keys=("lobby-11",))
        assert steam.route is None
        catalogue.hold_port = "31960"
        await click("lobby-11", "multiplayer-loading", focus="cancel")
        await click("cancel", "multiplayer", keys=("steam-public",))
        assert catalogue.cancelled_reads == ["31959", "31960"] and steam.cancelled == [11] and steam.route is None
        await click("steam-public", "join-steam-public", keys=("lobby-11",))
        catalogue.delay_portrait = True
        await click("lobby-11", "join-catalogue", keys=("character-" + CHARACTER,))
        assert not any(choice.avatar for choice in forms._page.choices)
        await click("character-" + CHARACTER, "join-confirm")
        await click("back", "join-catalogue", focus="character-" + CHARACTER)
        catalogue.portrait_ready = True
        async with asyncio.timeout(3):
            while not any(choice.avatar == AVATAR for choice in forms._page.choices):
                await asyncio.sleep(.04)
        await controls.input("avatar", "character-" + CHARACTER)
        await wait_menu("join-catalogue", focus="character-" + CHARACTER)
        catalogue.delay_portrait = False
        await click("character-" + CHARACTER, "join-confirm")
        steam.public_available = False
        searches = steam.searches
        await click("back", "join-steam-public", keys=("lobby-12", "lobby-14"), focus="lobby-12")
        assert steam.cancelled == [11, 11] and steam.searches == searches
        await click("lobby-14", "join-password", focus="password")
        assert steam.searches == searches + 1
        await controls.input("set", "password", "wrong")
        await click("connect", "join-password", focus="password")
        await controls.input("set", "password", "fixture-only-password")
        await click("connect", "join-catalogue", keys=("character-" + CHARACTER,))
        searches = steam.searches
        await click("back", "join-steam-public", focus="lobby-14")
        assert steam.searches == searches
        await click("back", "multiplayer", keys=("steam-public",))
        steam.invited = True
        await wait_menu("join-catalogue", keys=("character-" + CHARACTER,))
        await click("character-" + CHARACTER, "join-confirm")
        await click("confirm", "multiplayer-recovery", keys=("steam-public",), focus="join")
        assert requests[-1]["steam"] is True and steam.cancelled == [11, 11, 14, 13]
        assert owner._last_failure["code"] == "steam_lobby_closed" and "The Steam lobby closed" in forms._page.note
        assert [port for _, port, _ in catalogue.requests[1:]] == ["31960", "31962", "31962", "31962", "31960"]

        progress["step"] = "singleplayer"
        await click("back", "multiplayer", keys=("modes",))
        await click("modes", "modes")
        await click("singleplayer", "singleplayer")
        assert hashes() == before, "The form exercise changed a copied stock save"
        forbidden = ("title-handoff-session.tsv", "title-handoff-request.tsv", "title-join-creator-scope.txt")
        assert not any((bridge.directory / name).exists() for name in forbidden)
    finally:
        task.cancel()
        await asyncio.gather(task, return_exceptions=True)
    return {"verified": True, "pid": engine.pid, "pages": visited, "claims": requests, "cancelled_delete": True,
            "cancelled_join_reads": catalogue.cancelled_reads,
            "mock_public_and_invite": True, "native_failure_notices": True, "stock_widget_focus": True,
            "deletes_confirmed": len(deleted), "passwordless_catalogue": True,
            "protected_catalogue": True, "closed_lobby_back": True, "copied_saves_unchanged": True,
            "cached_lobby_back": True,
            "gameplay_refusal_reason": "wipe_in_progress", "steam_launch_refusal": "steam_lobby_closed",
            "manage_character_avatar": True, "delayed_manage_portrait": True,
            "join_character_avatar": True, "delayed_join_portrait": True}


async def run_fixture(engine):
    progress = {"step": "boot"}
    receipt = engine.bridge.directory / "native-title-forms-fixture.json"
    try:
        result = await verify(engine, progress)
    except Exception as error:
        runtime.write_json(receipt, {"verified": False, "pid": engine.pid, **progress,
                                     "type": type(error).__name__, "error": str(error)[:1400]})
        raise
    runtime.write_json(receipt, result)
