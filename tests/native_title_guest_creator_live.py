"""Exercise two stock guest Creator trips in one isolated native title."""

import asyncio
import os
import re
import traceback
import uuid
from unittest.mock import patch

from tools.silverfish import direct_ip, native_title_entry, runtime, service
from tools.silverfish.embedded_engine import _current_startup, assert_private_saved_tree
from tools.silverfish.local_bridge import LocalBridge, LocalCommandNotSubmitted
from tools.silverfish.native_guest_creator import valid_profile
from tools.silverfish.native_player_avatar import character_appearance
from tools.silverfish.native_title_forms import NativeTitleForms, NativeTitleFormWire
from tools.silverfish.steam_transport import PublicLobby, SteamRoute
from tools.silverfish.title_handoff import _isolated_stock_title
from tools.silverfish.title_join_settings import REQUEST_FILE, RESPONSE_FILE, TitleJoinSettings
from tools.silverfish.title_session import SessionPlan, TitleSession


RESULT = "native-title-guest-creator-fixture.json"
EXISTING = "0be6c472-da34-4420-9370-d09f159cf93e"
CREATED = "10b24b26-b834-4745-8f4e-b22e43ec181b"
NEW_NAME = "Juniper Étoile"
FINGERPRINT = "a" * 64
BUILD = "guest-creator-fixture-build"


class _Steam:
    version = BUILD

    def __init__(self):
        self.route = SteamRoute(11, 99, "127.0.0.1", 31960, FINGERPRINT)
        self.opened = self.cancelled = 0

    def poll_invite(self):
        return False

    async def public_lobbies(self):
        return (PublicLobby(11, "Fixture Public Host", BUILD, True, 99, FINGERPRINT),)

    async def open_lobby(self, lobby):
        assert lobby == self.route.lobby and self.opened == 0
        self.opened += 1
        return self.route

    async def cancel_title_route(self, route):
        assert route is self.route and self.cancelled == 0
        self.cancelled += 1

    def route_available(self, route):
        return route is self.route and not self.cancelled


class _Connection:
    def __init__(self):
        self.invite = {"catalogue": "scoped fixture"}

    def session(self):
        return self.invite


class _AuthenticatedCatalogue:
    """Replace transport requests while leaving draft and roster validation live."""

    def __init__(self, route, profile):
        self.route, self.profile = route, profile
        self.connection = _Connection()
        self.connects = self.reads = 0
        self.attempt = None
        self.model = None
        self.before_create = None

    async def connect(self, profile, address, port, password, build, protocol, *,
                      verified_fingerprint, require_trust):
        assert profile == self.profile
        assert (address, port, password, verified_fingerprint) == (
            self.route.host, self.route.port, "", self.route.fingerprint)
        assert require_trust is True and build == BUILD and protocol == service.PROTOCOL
        assert self.connects == 0, "Returning from the creator re-authenticated the Steam route"
        self.connects += 1
        return self.connection

    def validate(self, invite, build, *, catalog):
        assert invite is self.connection.invite and build == BUILD and catalog is True
        return invite

    async def catalog(self, invite, name, operation, *, appearance=None, profile=None):
        assert invite is self.connection.invite and self.connects == 1
        if name is not None:
            assert self.attempt is None, "The captured character was submitted more than once"
            assert re.fullmatch(r"[a-f0-9]{32}", operation) and operation.strip("0")
            assert name == NEW_NAME, name
            model = character_appearance(appearance)
            assert model and model.get("face"), appearance
            assert valid_profile(profile) and re.fullmatch(r"kit[0-4]", profile.split("|", 1)[0]), profile
            self.attempt = operation
            self.model = {"appearance": appearance, "profile": profile}
            if self.before_create is not None:
                await self.before_create()
            character = {"character_id": CREATED, "name": name}
            return {"ok": True, "character": character,
                    "characters": [{"character_id": EXISTING, "name": "Prior Character"}, character]}
        assert operation is None and appearance is None and profile is None
        self.reads += 1
        return {"ok": True, "characters": [{"character_id": EXISTING, "name": "Prior Character"}]}


def _workspace(engine):
    mailbox = engine.bridge.directory
    boot = _current_startup(())
    if boot.pid != engine.pid or not all(os.environ.get(name) == "1" for name in (
            "SILVERFISH_COOP_HEADLESS", "SILVERFISH_COOP_TITLE_FIXTURES", "SILVERFISH_COOP_NATIVE_TITLE_FORMS")):
        raise ValueError("The guest Creator fixture requires its isolated native title")
    if len(mailbox.parents) <= 5:
        raise ValueError("The guest Creator fixture mailbox is unavailable")
    work = mailbox.parents[4]
    if (work.name != "native-title-guest-creator-cold" or
            not re.fullmatch(r"native-title-guest-creator-[a-f0-9]{8}", work.parent.name) or
            work.resolve(strict=True) != work or mailbox.resolve(strict=True) != mailbox or
            mailbox.parents[2].parent != work / "titles" or engine.profile != mailbox.parents[2] / "game-user" or
            engine.bridge.local_bridge is not None):
        raise ValueError("The guest Creator fixture escaped its private profile")
    assert_private_saved_tree(engine.profile)
    return boot, work


async def verify(engine, progress):
    boot, work = _workspace(engine)
    bridge, saved = engine.bridge, engine.profile / "Saved"
    wire = NativeTitleFormWire.connect(boot.image)
    assert wire is not None and wire.lease

    def hashes():
        return {path.relative_to(saved).as_posix(): runtime._file_sha256(path)
                for path in (saved / "SaveGames").rglob("*.sav") if path.is_file()}

    baseline = hashes()
    assert "SaveGames/Config.sav" in baseline and len(baseline) >= 2, "Use copied stock saves to prove isolation"
    steam = _Steam()
    remote = _AuthenticatedCatalogue(steam.route, engine.profile)
    settings = TitleJoinSettings(work, bridge.directory, direct_profile=engine.profile, saved=saved,
                                 native_title=True, endpoint_fingerprint=lambda _host, _port: FINGERPRINT)
    forms = NativeTitleForms(wire, engine.read_native_title, saved, settings=settings, steam=steam)
    claims = []
    ready = asyncio.Event()

    def resolve(claim):
        draft, profile, character = claim.join_settings
        assert claim.action == "join" and profile == "" and character == CREATED
        assert settings.resolve(claim.generation, draft, character) is remote.connection
        assert steam.opened == remote.connects == 1 and not steam.cancelled
        claims.append({"character": character, "same_authenticated_route": True})
        raise ValueError("The fixture stops at the authenticated Join plan")

    async def never_start():
        raise AssertionError("The Creator fixture must stop at the resident Join plan")

    plan = SessionPlan(never_start, lambda: {}, lambda _: False, resolve_claim=resolve)
    owner = TitleSession(bridge, {"join": plan}, on_title_ready=ready.set,
                         title_saved_directory=saved, resident=True, native_forms=forms)
    return_generations = []

    async def renew_title_while_waiting():
        old = owner._handoff.generation
        assert old and old == forms._generation
        owner._handoff.close()
        async with asyncio.timeout(10):
            while True:
                generation = owner._handoff.generation
                if generation and generation != old and forms._generation == generation:
                    return_generations.extend((old, generation))
                    return
                await asyncio.sleep(.04)

    remote.before_create = renew_title_while_waiting
    lane = None
    task = None
    actions = []

    async def wait_menu(page, *, keys=(), after=0, previous_lease=None):
        current = None
        try:
            async with asyncio.timeout(20):
                while True:
                    if task.done():
                        await task
                        raise AssertionError("The title supervisor exited during the Creator trip")
                    raw = engine.read_native_title()
                    lease = wire.lease
                    if raw and lease and lease != previous_lease and raw[0] > after and wire.action(lease) is None:
                        frame = native_title_entry.parse_native_startup(*raw)
                        current = frame.get(native_title_entry.MENU_KEY)
                        if (_isolated_stock_title(frame, saved) and current and
                                current.get("name", current["page"]) == page and set(keys) <= set(current["actions"])):
                            return raw[0], lease, current
                    await asyncio.sleep(.04)
        except TimeoutError as error:
            raise AssertionError(f"Expected native title page {page}, observed {current}") from error

    async def command(key):
        nonlocal lane
        token = uuid.uuid4().hex
        body = f"{token}\tnative-title-menu-fixture\tclick\t{key}\n".encode()
        if lane is None:
            lane = LocalBridge.connect_native_title(boot.image)
        assert lane is not None
        try:
            raw = await lane.command(body, 8)
        except LocalCommandNotSubmitted:
            # Stock map travel can retire the title command attachment. A
            # command that was never submitted is safe on the new title lease.
            lane.close()
            lane = LocalBridge.connect_native_title(boot.image)
            assert lane is not None, "Could not reattach the returned title"
            raw = await lane.command(body, 8)
        frame = bridge._parse_status(raw, cache=False)
        assert frame is not None, raw
        assert frame["ack"]["id"] == token and frame["ack"]["result"] == "accepted", (key, frame["ack"])

    async def click(key, page, *, keys=()):
        raw = engine.read_native_title()
        await command(key)
        return await wait_menu(page, keys=keys, after=raw[0] if raw else 0)

    async def wait_creator(attempt=None, *, stage=None, after=0, fixture=False):
        status = None
        try:
            async with asyncio.timeout(22):
                while True:
                    if task.done():
                        await task
                        raise AssertionError("The title supervisor exited during stock creation")
                    active = attempt or forms.creator_attempt
                    if active:
                        status = wire.creator_status(active)
                        if status:
                            assert status.attempt == active
                            assert status.stage != "failed", status.diagnostic
                            if (status.revision > after and (stage is None or status.stage == stage)
                                    and (not fixture or status.fixture_result)):
                                return status
                    await asyncio.sleep(.035)
        except TimeoutError as error:
            visible = None if status is None else (status.stage, status.fixture_result, status.diagnostic)
            raise AssertionError(f"Expected guest Creator stage {stage}, fixture={fixture}, observed {visible}") from error

    async def editor_action(attempt, key, expected, value=""):
        async with asyncio.timeout(12):
            while True:
                before = wire.creator_status(attempt)
                assert before is not None and before.stage == "creating", (key, before)
                assert wire.creator_fixture(attempt, key, value), f"Could not queue stock editor action {key}"
                after = await wait_creator(attempt, after=before.revision, fixture=True)
                if key == "observe" and after.fixture_result == "stock_creator_menu_unavailable":
                    await asyncio.sleep(.05)
                    continue
                assert after.fixture_result == expected, (key, expected, after.fixture_result, after.diagnostic)
                actions.append((key, after.fixture_result))
                return

    async def enter_editor():
        seq, lease, _ = await wait_menu("join-catalogue", keys=("new-character", "character-" + EXISTING))
        await command("new-character")
        attempt = (await wait_creator(stage="creating")).attempt
        assert re.fullmatch(r"[0-9a-f]{32}", attempt) and attempt.strip("0")
        await editor_action(attempt, "observe", "page=0")
        assert hashes() == baseline, "The stock guest editor wrote a save before confirmation"
        return attempt, seq, lease

    try:
        with (patch.object(direct_ip, "connect", remote.connect),
              patch.object(service, "_character_catalog", remote.catalog),
              patch.object(service, "validate_invite", remote.validate),
              patch.object(service, "staged_build", return_value=BUILD)):
            task = asyncio.create_task(owner.run())
            await asyncio.wait_for(ready.wait(), 15)
            progress["step"] = "public lobby character list"
            await wait_menu("modes")
            await click("multiplayer", "multiplayer", keys=("join", "steam-public"))
            await click("steam-public", "join-steam-public", keys=("lobby-11",))
            await click("lobby-11", "join-catalogue", keys=("new-character", "character-" + EXISTING))
            assert remote.connects == remote.reads == 1 and remote.attempt is None, (remote.connects, remote.reads)

            progress["step"] = "cancel"
            cancelled, seq, lease = await enter_editor()
            await editor_action(cancelled, "cancel", "stock_back_invoked")
            returned, _, page = await wait_menu("join-catalogue", keys=("new-character", "character-" + EXISTING),
                                               after=seq, previous_lease=lease)
            assert "character-" + CREATED not in page["actions"]
            assert remote.connects == remote.reads == 1 and remote.attempt is None and not steam.cancelled
            assert hashes() == baseline, "Cancelling the guest creator changed a save"

            progress["step"] = "capture"
            captured, seq, lease = await enter_editor()
            assert captured != cancelled and seq >= returned
            await editor_action(captured, "locked", "campaign_locked")
            await editor_action(captured, "custom", "page=1")
            await editor_action(captured, "name", "name entered", NEW_NAME)
            await editor_action(captured, "guestnext", "page=3")
            await editor_action(captured, "finish", "stock_finish_invoked")
            await wait_menu("join-catalogue", keys=("character-" + CREATED, "character-" + EXISTING),
                            after=seq, previous_lease=lease)
            assert remote.attempt == captured and remote.connects == steam.opened == remote.reads == 1
            assert len(return_generations) == 2 and return_generations[1] == forms._generation
            assert not steam.cancelled and hashes() == baseline, "The successful trip left a transient save or dropped the lobby"

            progress["step"] = "join"
            await click("character-" + CREATED, "join-confirm", keys=("confirm",))
            await click("confirm", "multiplayer-recovery", keys=("join",))
            assert claims == [{"character": CREATED, "same_authenticated_route": True}]
            assert remote.attempt == captured and remote.connects == steam.opened == remote.reads == 1
            assert_private_saved_tree(engine.profile)
            assert hashes() == baseline
            forbidden = ("title-handoff-session.tsv", "title-handoff-request.tsv",
                         "title-join-creator-scope.txt", REQUEST_FILE, RESPONSE_FILE)
            assert not any((bridge.directory / name).exists() for name in forbidden)
    finally:
        if lane is not None:
            lane.close()
        if task is not None:
            task.cancel()
            await asyncio.gather(task, return_exceptions=True)
        await settings.close()
    return {"verified": True, "pid": engine.pid, "launches": 1, "actions": actions,
            "cancelled_without_save": True, "registered": claims, "captured_name": NEW_NAME,
            "capture": remote.model, "catalogue_reads": remote.reads, "steam_route_opens": steam.opened,
            "copied_saves_unchanged": True, "return_offer_renewed": len(return_generations) == 2}


async def run_fixture(engine):
    progress = {"step": "boot"}
    target = engine.bridge.directory / RESULT
    try:
        result = await verify(engine, progress)
    except Exception as error:
        runtime.write_json(target, {"verified": False, "pid": engine.pid, **progress,
                                    "type": type(error).__name__, "error": str(error)[:1400],
                                    "traceback": traceback.format_exc()[-3700:]})
        raise
    runtime.write_json(target, result)
