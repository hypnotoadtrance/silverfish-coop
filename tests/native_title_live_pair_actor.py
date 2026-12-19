"""Drive real native title widgets inside the isolated host and guest processes."""

import asyncio
import ctypes
import os
from pathlib import Path
import re
from uuid import UUID

from tools.silverfish import native_title_entry, runtime
from tools.silverfish.embedded_engine import _current_startup, assert_private_saved_tree
from tools.silverfish.local_bridge import _loaded_bridge_library
from tools.silverfish.title_handoff import _isolated_stock_title


_CASE = re.compile(r"native-title-live-pair-[a-f0-9]{8}")
_CAMPAIGN = re.compile(r"[A-Za-z0-9_-]{1,64}")
_TOKEN = re.compile(r"[a-f0-9]{32}")
_CHARACTER_NAME = "Joined Scout"
_TITLE_FILES = (
    "title-handoff-session.tsv", "title-handoff-request.tsv", "title-join-request.tsv",
    "title-join-response.tsv", "title-join-creator-scope.txt",
)


class Actor:
    def __init__(self, title, forms, supervisor, pair, boot, evidence):
        self.title = title
        self.forms = forms
        self.supervisor = supervisor
        self.pair = pair
        self.wire = forms._wire
        self.saved = title.profile / "Saved"
        self.evidence = evidence
        library = _loaded_bridge_library(boot.image)
        assert library is not None, "The isolated title's native mod is not loaded"
        self.submit = library.SilverfishTitleFormFixtureSubmitV1
        self.submit.argtypes = [ctypes.c_uint64, ctypes.c_char_p, ctypes.c_uint32]
        self.submit.restype = ctypes.c_uint64
        self.result = library.SilverfishTitleFormFixtureResultV1
        self.result.argtypes = [ctypes.c_uint64, ctypes.c_uint64]
        self.result.restype = ctypes.c_int

    def sample(self):
        raw = self.title.read_native_title()
        lease = self.wire.lease
        if raw is None or not lease:
            return None
        frame = native_title_entry.parse_native_startup(*raw)
        assert _isolated_stock_title(frame, self.saved), "The title did not qualify its private save directory"
        if self.wire.lease == lease:
            return raw[0], lease, frame.get(native_title_entry.MENU_KEY)
        return None

    async def page(self, name, *, keys=(), after=0, previous_lease=None, no_password=False, characters=None):
        current = None
        try:
            async with asyncio.timeout(30):
                while True:
                    sample = self.sample()
                    if sample is not None:
                        revision, lease, current = sample
                        if current is not None:
                            seen = current.get("name", current["page"])
                            if no_password:
                                assert seen != "join-password" and current["focus"] != "password", (
                                    "The open Direct IP lobby prompted for a password"
                                )
                            if (revision > after and lease != previous_lease and seen == name
                                    and set(keys) <= set(current["actions"])):
                                if characters is not None:
                                    assert "retry-create" not in current["actions"], "The host did not confirm creation"
                                    if sum(key.startswith("character-") for key in current["actions"]) != characters:
                                        await asyncio.sleep(.03)
                                        continue
                                self.evidence["pages"].append({"name": seen, "revision": revision,
                                                               "lease": lease, "actions": current["actions"]})
                                return sample
                    await asyncio.sleep(.03)
        except TimeoutError as error:
            raise AssertionError(f"Expected native title page {name}, last page {current}") from error

    async def input(self, *parts):
        lease = self.wire.lease
        payload = ("\t".join(parts) + "\n").encode("utf-8")
        serial = self.submit(lease, payload, len(payload))
        assert lease and serial, f"Could not queue native title action {parts[:2]}"
        async with asyncio.timeout(10):
            while (result := self.result(lease, serial)) == 0:
                await asyncio.sleep(.02)
        assert result == 1, (parts[:2], result)
        self.evidence["title_inputs"].append({"operation": parts[0], "key": parts[1], "serial": serial})

    async def click(self, key, name, **options):
        observed = self.sample()
        await self.input("click", key)
        return await self.page(name, after=observed[0] if observed else 0, **options)

    async def admission(self, action):
        try:
            async with asyncio.timeout(20):
                while True:
                    status = self.supervisor._published or {}
                    attempt = status.get("attempt") or {}
                    if attempt.get("action") == action:
                        assert status["state"] != "failed", status.get("last_failure")
                        if status["state"] in {"starting", "ready"}:
                            assert _TOKEN.fullmatch(attempt.get("request_id", ""))
                            return attempt
                    await asyncio.sleep(.025)
        except TimeoutError as error:
            raise AssertionError(f"The title supervisor did not admit {action}") from error

    async def host(self, campaign, port):
        await self.click("host", "host-menu", keys=("new",))
        resume = (self.pair / "resume.json").is_file()
        if resume:
            _, _, menu = await self.click("browse", "host-browse", keys=("back",))
            key, = (key for key in menu["actions"] if key.startswith("load-"))
            await self.click(key, "host-settings", keys=("submit", "password-mode"))
        else:
            await self.click("new", "host-settings", keys=("submit", "password-mode"))
        scenario = self.pair / "crossroads-enabled.json"
        if scenario.is_file() and runtime.read_json(scenario).get("friendly_fire", True):
            await self.click("friendly-fire", "host-settings", keys=("submit", "friendly-fire"))
        if not resume:
            await self.input("set", "campaign", campaign)
        await self.input("set", "bind", "127.0.0.1")
        await self.input("set", "port", str(port))
        await self.input("click", "submit")
        return {"admission": await self.admission("host")}

    async def host_ready(self, campaign, port):
        target = self.pair / "host-ready.json"
        async with asyncio.timeout(160):
            while not target.is_file():
                await asyncio.sleep(.10)
        status = runtime.read_json(target, limit=4096)
        assert (status["campaign"], status["port"]) == (campaign, port), status
        assert type(status["pid"]) is int and status["pid"] > 0 and status["pid"] != self.title.pid, status
        assert isinstance(status["map"], str) and status["map"].startswith("/Game/"), status
        return status

    async def creator_status(self, attempt=None, *, stage=None, after=0, receipt=False):
        last = None
        try:
            async with asyncio.timeout(28):
                while True:
                    active = attempt or self.forms.creator_attempt
                    if active:
                        last = self.wire.creator_status(active)
                        if last is not None:
                            assert last.attempt == active and last.stage != "failed", last
                            if (last.revision > after and (stage is None or stage == last.stage)
                                    and (not receipt or last.fixture_result)):
                                return last
                    await asyncio.sleep(.03)
        except TimeoutError as error:
            raise AssertionError(f"Expected stock guest editor stage {stage}, last staged receipt {last}") from error

    async def editor_input(self, attempt, key, expected, value=""):
        async with asyncio.timeout(14):
            while True:
                before = self.wire.creator_status(attempt)
                assert before is not None and before.stage == "creating", before
                assert self.wire.creator_fixture(attempt, key, value), f"Could not queue stock editor action {key}"
                after = await self.creator_status(attempt, after=before.revision, receipt=True)
                if key == "observe" and after.fixture_result == "stock_creator_menu_unavailable":
                    await asyncio.sleep(.05)
                    continue
                assert after.fixture_result == expected, (key, expected, after)
                self.evidence["editor_inputs"].append({"key": key, "result": after.fixture_result})
                return

    def save_hashes(self):
        return {path.relative_to(self.saved).as_posix(): runtime._file_sha256(path)
                for path in (self.saved / "SaveGames").rglob("*.sav") if path.is_file()}

    async def guest(self, campaign, port):
        self.evidence["step"] = "waiting_for_host"
        host = await self.host_ready(campaign, port)
        before = self.save_hashes()

        self.evidence["step"] = "direct_address"
        await self.click("join", "join-address", keys=("connect",), no_password=True)
        await self.input("set", "address", "127.0.0.1")
        await self.input("set", "port", str(port))
        if (self.pair / "resume.json").is_file():
            character = runtime.read_json(self.pair / "resume.json")["character"]
            await self.input("click", "connect")
            async with asyncio.timeout(30):
                while True:
                    sample = self.sample()
                    if sample and sample[2] and sample[2].get("name", sample[2]["page"]) in ("join-trust", "join-catalogue"):
                        break
                    await asyncio.sleep(.05)
            if "trust" in sample[2]["actions"]:
                await self.input("click", "trust")
            key = "character-" + character
            await self.page("join-catalogue", keys=(key,), no_password=True, characters=1)
            await self.click(key, "join-confirm", keys=("confirm",), no_password=True)
            await self.input("click", "confirm")
            return {"admission": await self.admission("join"), "character_id": character,
                    "host_pid": host["pid"], "resumed": True}
        await self.click("connect", "join-trust", keys=("trust",), no_password=True)
        revision, lease, _ = await self.click("trust", "join-catalogue", keys=("new-character",),
                                              no_password=True, characters=0)

        self.evidence["step"] = "stock_guest_editor"
        await self.input("click", "new-character")
        attempt = (await self.creator_status(stage="creating")).attempt
        assert _TOKEN.fullmatch(attempt) and attempt.strip("0")
        for key, expected, value in (
            ("observe", "page=0", ""),
            ("custom", "page=1", ""),
            ("name", "name entered", _CHARACTER_NAME),
            ("guestnext", "page=3", ""),
            ("finish", "stock_finish_invoked", ""),
        ):
            await self.editor_input(attempt, key, expected, value)

        self.evidence["step"] = "select_created_character"
        _, _, menu = await self.page("join-catalogue", keys=("new-character",), after=revision,
                                     previous_lease=lease, no_password=True, characters=1)
        key, = (key for key in menu["actions"] if key.startswith("character-"))
        character = key.removeprefix("character-")
        assert str(UUID(character)) == character
        assert self.save_hashes() == before, "Guest stock creation changed the copied local saves"
        await self.click(key, "join-confirm", keys=("confirm",), no_password=True)
        await self.input("click", "confirm")
        return {"admission": await self.admission("join"), "character_id": character,
                "character_name": _CHARACTER_NAME, "creator_attempt": attempt, "host_pid": host["pid"],
                "open_host_no_password_prompt": True, "copied_saves_unchanged_at_creation": True}


def _qualify(title, forms, supervisor, pair: Path, role: str):
    if role not in {"host", "guest"} or pair.name != "pair" or not _CASE.fullmatch(pair.parent.name):
        raise ValueError("Expected a private native title pair")
    if (pair.resolve(strict=True) != pair or not pair.is_dir() or forms is None
            or supervisor._native_forms is not forms or supervisor._bridge is not title.bridge
            or title.profile.name != "game-user" or title.profile.parent.parent != pair.parent / role / "titles"
            or title.bridge.local_bridge is not None):
        raise ValueError("The native title actor escaped its private profile")
    boot = _current_startup(())
    if boot.pid != title.pid or not all(os.environ.get(key) == "1" for key in (
        "SILVERFISH_COOP_HEADLESS", "SILVERFISH_COOP_TITLE_FIXTURES", "SILVERFISH_COOP_NATIVE_TITLE_FORMS",
    )):
        raise ValueError("The native title actor requires its isolated fixture opt-in")
    assert_private_saved_tree(title.profile)
    return boot


async def _run(title, forms, supervisor, pair, role, boot, target):
    evidence = {"pid": title.pid, "role": role, "step": "title", "pages": [], "title_inputs": [], "editor_inputs": []}
    try:
        settings = runtime.read_json(pair / "settings.json", limit=4096)
        campaign, port = settings["campaign"], settings["port"]
        assert set(settings) == {"campaign", "port"} and _CAMPAIGN.fullmatch(campaign)
        assert type(port) is int and 1 <= port <= 65535
        evidence.update(campaign=campaign, port=port)
        actor = Actor(title, forms, supervisor, pair, boot, evidence)
        await actor.page("modes", keys=("multiplayer",))
        await actor.click("multiplayer", "multiplayer", keys=("host" if role == "host" else "join",))
        evidence["step"] = "host_form" if role == "host" else "join_form"
        prepared = await (actor.host(campaign, port) if role == "host" else actor.guest(campaign, port))
        assert not any((title.bridge.directory / name).exists() for name in _TITLE_FILES), "The native form used TSV"
        evidence.update(prepared, step="selected", verified=True, title_tsv_absent=True)
    except Exception as error:
        evidence.update(verified=False, error_type=type(error).__name__, error=str(error)[:1600])
    runtime.write_json(target, evidence)


async def run_fixture(title, forms, supervisor, pair: Path, role: str) -> asyncio.Task:
    """Schedule the title input actor beside the production supervisor."""
    boot = _qualify(title, forms, supervisor, pair, role)
    target = pair / f"{role}-title-input.json"
    if target.exists():
        raise ValueError("The native title fixture receipt already exists")
    return asyncio.create_task(_run(title, forms, supervisor, pair, role, boot, target))
