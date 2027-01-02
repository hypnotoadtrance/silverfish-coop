"""Verify fresh host appearance and optional shared Dock outcomes over native Direct IP."""

import argparse
import asyncio
from contextlib import ExitStack, contextmanager
from datetime import datetime, timezone
from hashlib import sha256
import json
import os
from pathlib import Path, PurePosixPath
import re
import shutil
import subprocess
from time import monotonic
from unittest.mock import patch
import uuid
from zipfile import ZipFile

from live_native_title_pair import ISOLATED, TUTORIAL, Seat, apply_archive, read_until
from live_native_title_pair import embedded_startup, resident_avatar, runtime, smoke, stock_save_hashes
from bootstrap import resident_boot_config, resident_drop
from tools.silverfish.travel import CROSSROADS, OBSERVATORY, SCAV_BAR
from tools.silverfish.udp_ownership import verify_loopback_socket
from tests.review_video import Review
from tests.pair_events import audit_events, verify_tv_impact
from native_crossroads_live import run_crossroads, verify_player_impact


TITLE = Path("titles/local")
BINARIES = runtime.SHIPPING.parent
MODS = BINARIES / "ue4ss/Mods"
EMBEDDED = MODS / runtime.PRIVATE_NATIVE_MOD
LOADER = BINARIES / runtime.CPP_RUNTIME_DLL
BOOT = EMBEDDED / runtime.PRIVATE_NATIVE_DESCRIPTOR
MANIFEST = EMBEDDED / "runtime/runtime-manifest.json"


def qualify_bundle(bundle):
    fixed = {
        LOADER, BINARIES / "dwmapi.dll", BINARIES / "ue4ss/LICENSE", BINARIES / "ue4ss/UE4SS-settings.ini",
        BINARIES / runtime.CPP_ADDON_DLL, MODS / runtime.CPP_MOD_NAME / "enabled.txt",
        EMBEDDED / "dlls/main.dll", EMBEDDED / "enabled.txt", BOOT,
        runtime.PORTABLE_STAGE_MANIFEST, Path("SilverFish/Silverfish-Coop-README.txt"),
    }
    paths = [PurePosixPath(member.filename) for member in bundle.infolist()]
    allowed = {path.as_posix() for path in fixed}
    runtime_dir = PurePosixPath((EMBEDDED / "runtime").as_posix())
    if (not {BOOT.as_posix(), LOADER.as_posix(), MANIFEST.as_posix()} <= {path.as_posix() for path in paths}
            or any(path.as_posix() not in allowed and
                   (not path.is_relative_to(runtime_dir) or path.suffix.casefold() == ".lua") for path in paths)):
        raise ValueError("Use the private fresh-host archive with native-only co-op modules")


@contextmanager
def stage_replica(game, bundle, work, name, port, proof, source_checkout):
    if game not in (ISOLATED / "A", ISOLATED / "B") or game.resolve(strict=True) != game:
        raise ValueError("Use the existing isolated A and B replicas")
    prior = (MODS / "SilverfishCoop", MODS / "SilverfishCoopBootstrap", MODS / "mods.txt",
             EMBEDDED / runtime.PORTABLE_NATIVE_DESCRIPTOR, EMBEDDED / resident_boot_config.DESCRIPTOR)
    hold = game / f".fresh-host-hold-{uuid.uuid4().hex}"
    hold.mkdir()
    moved = []
    log = game / BINARIES / "ue4ss/UE4SS.log"
    try:
        for relative in (*prior, log.relative_to(game)):
            source = game / relative
            if not os.path.lexists(source):
                continue
            runtime._ordinary_private_path(source, directory=source.is_dir())
            target = hold / source.name
            source.rename(target)
            moved.append((source, target))

        with apply_archive(game, bundle, proof["archive_files_restored"], qualify=lambda game, _: None):
            loader_hash = runtime._file_sha256(game / LOADER)
            official = resident_boot_config.install_stock.UE4SS_OFFICIAL
            if loader_hash not in (official[runtime.CPP_RUNTIME_DLL], resident_drop._OBJECT_INDEX_LOADER_SHA256):
                raise ValueError("The private archive uses an unrecognized UE4SS loader")
            with patch.dict(official, {runtime.CPP_RUNTIME_DLL: loader_hash}), patch.object(runtime, "REPO", source_checkout):
                descriptor = resident_boot_config.configure(
                    game, work, campaign=name, port=port, native_only=True, isolated=True, bind="127.0.0.1",
                )
            try:
                yield {
                    "gameplay_sha256": runtime._file_sha256(game / BINARIES / runtime.CPP_ADDON_DLL),
                    "worker_manifest_sha256": runtime._file_sha256(game / MANIFEST),
                    "embedded_sha256": runtime._file_sha256(game / EMBEDDED / "dlls/main.dll"),
                    "loader_sha256": loader_hash,
                }
            finally:
                descriptor.unlink(missing_ok=True)
    finally:
        if log.is_file():
            runtime._ordinary_private_path(log)
            log.rename(work / "UE4SS.log")
        for source, target in reversed(moved):
            if source.parent.resolve(strict=True) != source.parent or os.path.lexists(source):
                raise ValueError(f"Cannot restore original replica file {source}")
            runtime._ordinary_private_path(target, directory=target.is_dir())
            target.rename(source)
        hold.rmdir()
        proof["replica_files_restored"][game.name] = True


def require_idle_replicas(replicas):
    output = subprocess.run(
        ["powershell", "-NoProfile", "-NonInteractive", "-Command",
         "ConvertTo-Json -Compress -InputObject @(Get-CimInstance Win32_Process "
         "-Filter \"Name = 'SilverFish-Win64-Shipping.exe'\" | Select-Object -ExpandProperty ExecutablePath)"],
        check=True, capture_output=True, text=True, timeout=15,
    ).stdout
    running = {Path(path) for path in json.loads(output or "[]") if path}
    if running & {game / runtime.SHIPPING for game in replicas.values()}:
        raise RuntimeError("An isolated replica is already running")


def avatar_wire_evidence(frame, prepared, area=TUTORIAL):
    rows = resident_avatar.guest_rows(frame.get("gameplay", {}).get(resident_avatar.FRAME),
                                      area, frame.get("zone_epoch"))
    for row in rows or ():
        player_id, revision = resident_avatar.decode_row(row)
        if player_id != prepared["player_id"]:
            continue
        fields = row.split("|")
        if (fields[7:10] == ["0.12500,0.37500,0.62500,1.00000", prepared["face"], prepared["plumage"]]
                and (fields[14], fields[16]) == (prepared["armor_class"], prepared["held_class"])):
            return {"player_id": player_id, "revision": revision, "row": row}
    return None


async def play_pair(seats, shared, proof, review):
    flag = shared / "crossroads-enabled.json"
    area = runtime.read_json(flag).get("area", CROSSROADS) if flag.is_file() else TUTORIAL

    def native_pawn(name):
        return isinstance(name, str) and name.startswith(f"Player_FP_C {area}.{area.split('/')[-1]}:PersistentLevel.")

    host, guest = (seats[role] for role in ("host", "guest"))
    host_pid, guest_pid = (seat.bridge.process.pid for seat in (host, guest))
    proof["step"] = "fresh_host"
    review.mark("Fresh campaign and character creation")
    creator, host_input, hosted = await asyncio.gather(
        read_until(shared / "host-creator-input.json", host, lambda row: row["verified"], timeout=100),
        read_until(shared / "host-title-input.json", host, lambda row: row["verified"], timeout=100),
        read_until(host.campaign / "run/status.json", host, lambda row: row.get("state") == "hosting"
                   and row.get("game", {}).get("map") == area, timeout=100),
    )
    scope = hosted["game"]["save_scope"]
    assert all(row["pid"] == host_pid for row in (creator, host_input, hosted))
    assert creator["scope"] == scope
    assert creator["listener_absent_before_finish"] and host_input["title_tsv_absent"]
    assert hosted["game"]["native_stock_creator"]["state"] == "verified"
    assert native_pawn(hosted["game"]["pawns"]["local"]["name"])
    assert hosted["endpoint"] == {"address": "127.0.0.1", "port": host.port}
    assert hosted["game"]["server_connection"] is False
    verify_loopback_socket(host_pid, host.port)
    proof.update(host_creator=creator, map=area, host_port=host.port)
    runtime.write_json(shared / "host-ready.json",
                       {"pid": host_pid, "campaign": host.campaign.name, "port": host.port, "map": area})
    print("Fresh host completed stock creation and entered", area, flush=True)

    proof["step"] = "guest_join"
    review.mark(f"Host ready in {area.rsplit(chr(47), 1)[-1]} / guest joining")
    guest_status = guest.client / "run/status.json"
    guest_input, joined, peer = await asyncio.gather(
        read_until(shared / "guest-title-input.json", guest, lambda row: row["verified"], timeout=135),
        read_until(guest_status, guest, lambda row: row.get("state") == "connected"
                   and row.get("gameplay_fresh") is True, timeout=150),
        read_until(shared / "host-peer.json", host, lambda row: row["verified"], timeout=150),
    )
    assert guest_input["title_tsv_absent"] and guest_input["open_host_no_password_prompt"]
    assert guest_input["host_pid"] == peer["pid"] == host_pid and guest_input["pid"] == joined["pid"] == guest_pid
    character = guest_input["character_id"]
    game = joined["game"]
    assert character == joined["character_id"] == peer["character_id"]
    assert game["save_scope"] == uuid.UUID(character).hex and peer["scope"] == scope
    assert game["map"] == area and game["server_connection"] and native_pawn(game["pawns"]["local"]["name"])
    assert peer["generation"] == hosted["generation"] and native_pawn(peer["pawn"])
    guest_port = joined["unreal_local_port"]
    assert guest_port != host.port
    verify_loopback_socket(guest_pid, guest_port)
    proof.update(core_pair_verified=True, guest_title=guest_input, guest_unreal_port=guest_port,
                 host_peer_pawn=peer["pawn"], guest_local_pawn=game["pawns"]["local"]["name"])
    print("Guest joined the fresh host over Direct IP and both peers verified its stock pawn", flush=True)

    proof["step"] = "host_avatar_projection"
    review.mark("Both players admitted / inspect equipment")
    prepared, rendered = await asyncio.gather(
        read_until(shared / "host-avatar.json", host, lambda row: row["verified"], timeout=40),
        read_until(shared / "guest-avatar.json", guest, lambda row: row["verified"], timeout=40),
    )
    assert (prepared["pid"], prepared["scope"]) == (host_pid, scope)
    assert (rendered["pid"], rendered["scope"], rendered["character_id"]) == (guest_pid, game["save_scope"], character)
    assert rendered["player_id"] == prepared["player_id"]
    for field in ("face", "plumage", "armor_mesh", "held_mesh", "armor_class", "held_class"):
        assert rendered[field] == prepared[field], (field, prepared[field], rendered[field])
    received = await read_until(guest_status, guest, lambda row: avatar_wire_evidence(row, prepared, area) is not None,
                               timeout=8)
    assert all(seat.bridge.process.poll() is None for seat in seats.values())
    proof.update(host_avatar=prepared, guest_avatar=rendered, guest_wire=avatar_wire_evidence(received, prepared, area),
                 step="visual_check")
    review.mark("Guest confirmed host rig / observer framing")
    if review.enabled:
        await asyncio.sleep(5)
        if any(seat.bridge.process.poll() is not None for seat in seats.values()):
            raise RuntimeError("A seat exited during the visual check")
    print("Both peers joined and the guest's live avatar matches the host's face, eyes, armor and held rig",
          flush=True)

    if (shared / "dock-enabled.json").is_file():
        proof["step"] = "dock"
        await check_dock(seats, shared, proof, review)
    if (shared / "encounter-enabled.json").is_file():
        proof["step"] = "encounter"
        await check_encounter(seats, shared, proof, review)
    if (shared / "campaign-enabled.json").is_file():
        from native_campaign_live import run_campaign
        await run_campaign(seats, shared, proof, review)
    if area in (CROSSROADS, OBSERVATORY, SCAV_BAR):
        proof["step"] = "crossroads"
        await run_crossroads(seats, shared, proof, review)
    proof["step"] = "complete"


def check_saved_pair(directory: Path, profile: Path, area=TUTORIAL) -> dict:
    """Read the primary checkpoint via the title picker after both processes exit."""
    from tools.silverfish import service

    checkpoint = service.menu_host_checkpoint(directory, profile=profile, require_scoped=True)
    assert checkpoint and checkpoint == json.loads((directory / "save/campaign.json").read_bytes())
    assert service.menu_host_start(directory, profile=profile, require_scoped=True) == ("resume", area)
    assert len(checkpoint["guests"]) == len(checkpoint["characters"]) == 1
    character, = checkpoint["characters"].values()
    assert character["guest_id"] in checkpoint["guests"]
    assert character["state"]["creator_appearance"] and character["state"]["creator_profile"]
    storage = checkpoint["world"]["native_host_save"]
    path, = (profile / "Saved/SaveGames/SilverfishCoop").glob("*/" + storage["slot"] + ".sav")
    data = path.read_bytes()
    assert len(data) == storage["size"] and sha256(data).hexdigest() == storage["sha256"]
    return {"revision": checkpoint["revision"], "scoped_bytes": len(data), "resume": True, "guest": True}


async def check_encounter(seats, shared, proof, review):
    steps = proof["encounter"] = []

    async def request(step):
        number = len(steps)
        roles = ("guest",) if step == "input" else ("host", "guest")
        # Both actors follow the same step counter, including guest-only input.
        pids = {role: seats[role].bridge.process.pid for role in ("host", "guest")}
        runtime.write_json(shared / f"encounter-{number}.json", dict(pids, step=step))
        replies = {}
        steps.append(dict(step=step, replies=replies))
        for role in roles:
            row = await read_until(shared / f"encounter-{number}-{role}.json", seats[role],
                                   lambda value: "verified" in value, timeout=9)
            replies[role] = row
            if (row["pid"], row["role"], row["scope"], row["step"], row["verified"]) != (
                    pids[role], role, proof[role + "_avatar"]["scope"], step, True):
                raise RuntimeError(f"{role} {step} failed: {row.get('error', 'wrong visit')}")
            print(step, role, row["message"], flush=True)
        return [row["message"] for row in replies.values()]

    async def read():
        state = []
        for message in await request("read"):
            label, alive, hp, count = message.split("|")
            assert label == "worker" and alive in ("0", "1")
            state.append((alive == "1", float(hp), int(count)))
        return state

    review.mark("Dock worker / prepare guest")
    assert await request("prepare") == ["encounter-prepared"] * 2
    await asyncio.sleep(2)
    host, guest = await read()
    assert host[0] and guest[0] and min(host[1], guest[1]) > 0 and host[2] == guest[2] == 8
    last_sequence = 0
    for index in range(8):
        review.mark(f"Dock worker / guest input {index + 1}")
        result, = await request("input")
        label, sequence, before, after, births = result.split("|")
        assert label == "input" and int(sequence) > last_sequence and int(births) > 0
        last_sequence = int(sequence)
        assert int(before) == guest[2] == int(after) + 1
        await asyncio.sleep(1.6)
        host, guest = await read()
        if not host[0] or not guest[0]:
            await asyncio.sleep(2)
            host, guest = await read()
            break
        assert abs(host[1] - guest[1]) < .01, "Worker health disagrees after guest input"
        assert host[2] == guest[2] == int(after), "Guest inventory disagrees after input"
    assert host[2] == guest[2] == int(after), "Inventory debit disagrees"
    assert host[0] == guest[0], "Worker death disagrees"
    assert not host[0], "Both workers still alive after guest inputs"
    review.mark("Dock worker / death confirmed on both seats")


def dock_findings(rows):
    issues = []
    devices = ("Prop_Radio01_C_3", "CircutBox_BP_C_1")
    for stage, expected in (("baseline", ("off", "on")), ("change", ("on", "off")),
                            ("changed", ("on", "off")), ("restore", ("off", "on")),
                            ("restored", ("off", "on"))):
        for role in (("guest",) if stage in ("change", "restore") else ("guest", "host")):
            row = rows[stage][role]
            for device, desired in zip(("radio", "circuit"), expected):
                if row[device] != desired:
                    issues.append(f"{stage} {role} {device} expected {desired}, saw {row[device]}")
            if stage in ("changed", "restored"):
                # A matching final state alone can hide a rolled-back preview.
                # Require receipts for the exact devices in both processes.
                receipts = {entry[1]["actor"].rsplit(".", 1)[-1]: entry[1]["powered"]
                            for entry in row.get("trace", [])
                            if entry[0] == role and isinstance(entry[1], dict) and entry[1].get("origin") == "player"}
                for name, desired in zip(devices, expected):
                    if receipts.get(name) is not (desired == "on"):
                        issues.append(f"{stage} {role} missing {name} receipt")
        if "host" in rows[stage]:
            host, guest = rows[stage]["host"], rows[stage]["guest"]
            if (host["life"] != "alive" or guest["life"] != "alive" or not host["resolved"]
                    or not guest["worker"] or guest["worker"] != host["worker"]):
                issues.append(f"{stage} worker identity or live target unavailable")
    return issues


async def check_dock(seats, shared, proof, review):
    rows = proof["dock"] = {}
    for stage, delay in (("baseline", 0), ("change", 1.5), ("changed", 5), ("restore", 1.5), ("restored", 5)):
        # Wait past the four-second local preview before reading each settled state.
        await asyncio.sleep(delay)
        roles = ("guest",) if stage in ("change", "restore") else ("guest", "host")
        pids = {role: seats[role].bridge.process.pid for role in roles}
        review.mark("Dock / " + stage)
        runtime.write_json(shared / f"dock-{stage}.json", pids)
        rows[stage] = {}
        for role in roles:
            row = await read_until(shared / f"dock-{stage}-{role}.json", seats[role],
                                   lambda value: value.get("verified") is True, timeout=10)
            if (row["scope"], row["pid"], row["role"], row["stage"]) != (
                    proof[role + "_avatar"]["scope"], pids[role], role, stage):
                raise RuntimeError("Dock observation belongs to a different session")
            rows[stage][role] = row
            print(stage, role, row["radio"], row["circuit"], row["worker"], row["life"], flush=True)
    proof["dock_findings"] = dock_findings(rows)
    if proof["dock_findings"]:
        raise AssertionError(proof["dock_findings"])


async def replace_guest(seats, shared, proof, processes):
    """Drop only our disposable guest and rejoin the same still-running host."""
    from tools.silverfish.control import current_status

    host, guest = seats["host"], seats["guest"]
    old = proof["resume"]
    original = processes["guest"]
    if original is not guest.bridge.process or original.pid != proof["pids"]["guest"] or original.poll() is not None:
        raise RuntimeError("Expected the active private guest")
    before = await current_status(host.campaign / "run")
    if before.get("pid") != processes["host"].pid or before["state"] != "hosting":
        raise RuntimeError("The original host was unavailable")
    proof["step"] = "interrupt_guest"
    started = monotonic()
    await runtime.stop_game(original)
    record = proof["guest_replacement"] = dict(previous_pid=original.pid, exit_code=original.returncode,
                                                host_generation=before["generation"])
    for name in ("guest-avatar.json", "guest-title-input.json"):
        (shared / name).rename(shared / ("before-" + name))
    previous = guest.bridge.directory
    if previous.exists():
        runtime._ordinary_private_path(previous, directory=True)
        if previous.parent != shared.parent / "guest" / TITLE / "run/game-bridge":
            raise RuntimeError("Unexpected previous guest mailbox")
        previous.rename(shared / "previous-guest-mailbox")
    proof["step"] = "replace_guest"
    replacement = processes["guest"] = smoke.launch_portable(ISOLATED / "B", guest.profile, rendered=True)
    proof["launches"] += 1
    proof["pids"]["guest"] = replacement.pid
    # The first guest has already consumed all earlier fixture commands.
    runtime.write_json(shared / "replacement.json",
                       {"pid": replacement.pid, "next": len(proof.get("campaign_steps", []))})
    mailbox = await smoke.discover_mailbox(shared.parent / "guest" / TITLE / "run/game-bridge", replacement)
    if runtime.read_json(mailbox / embedded_startup.UNIFIED_FILE) != {
            "schema": 1, "campaign": host.campaign.name, "bind": "127.0.0.1", "port": host.port}:
        raise RuntimeError("Replacement guest had the wrong startup settings")
    seat = seats["guest"] = Seat(guest.profile, guest.campaign, guest.client, guest.port,
                                  runtime.Bridge(mailbox, replacement))
    for name in ("guest-title-input", "guest-avatar"):
        receipt = await read_until(shared / (name + ".json"), seat, lambda r: r.get("verified"))
        if not receipt.get("resumed") or receipt["pid"] != replacement.pid:
            raise RuntimeError("Missing replacement receipt")
        if name == "guest-title-input":
            if receipt["character_id"] != old["character"] or receipt["host_pid"] != before["pid"]:
                raise RuntimeError("Reconnected to a different campaign or character")
        elif receipt["scope"] != proof["guest_avatar"]["scope"] or receipt["map"] != old["area"]:
            raise RuntimeError("Guest did not restore their own save")
    async with asyncio.timeout(15):
        while True:
            frame = await current_status(host.campaign / "run")
            if (frame["pid"], frame["generation"], frame["state"]) != (before["pid"], before["generation"], "hosting"):
                raise RuntimeError("Host session restarted during guest loss")
            play = frame["gameplay"]
            members = frame["game"]["native_guest_save_members"]
            players = play["players"]
            pawns = [play["native_pawns"].get(role) for role, player in players.items()
                     if player.get("character_id") == old["character"]]
            if (len(players) == 2 and len(pawns) == len(members) == 1
                    and members.get(pawns[0], {}).get("state") == "bound"):
                record.update(bound_pawn=pawns[0], seconds=round(monotonic() - started, 2))
                break
            await asyncio.sleep(.25)


async def verify(archive, digest, *, source_checkout, stage_only, deadline=None, review_video=False, dock=False,
                 encounter=False, wipe=False, campaign=False, resume=None, ending_only=False, bounty=False,
                 rejoin_only=False, travel_guard=False, settle_debt=False, interrupt_guest=False,
                 friendly_fire=True, guest_first=False, animation_pass=False, recovery_pair=False, combat_recovery=False,
                 device_pass=False, glass_pass=False):
    if not re.fullmatch(r"[0-9a-f]{64}", digest) or runtime._file_sha256(archive) != digest:
        raise ValueError("The private archive does not match its pinned SHA-256")
    stock_root = ISOLATED / "title-stock-baseline"
    stock = sorted((stock_root / "Saved/SaveGames").glob("*.sav"))
    immutable = {slot: sha for slot, sha in stock_save_hashes(stock_root).items() if slot.casefold() != "config.sav"}
    if not immutable:
        raise ValueError("The isolated stock save baseline is missing")
    for source in stock:
        runtime._ordinary_private_path(source)
    replicas = {role: ISOLATED / letter for role, letter in (("host", "A"), ("guest", "B"))}
    require_idle_replicas(replicas)
    token = uuid.uuid4().hex[:8]
    name = "native-title-pair-" + token
    case = ISOLATED / "proof" / ("native-title-live-pair-" + token)
    shared = case / "pair"
    shared.mkdir(parents=True)
    if (source_checkout / "native/native_crossroads.cpp.inc").is_file():
        if dock or encounter:
            raise ValueError("Use a Dock build for --dock or --encounter")
        avatar = (source_checkout / "native/native_fresh_host_avatar.cpp.inc").read_bytes()
        area = next((location for location in (SCAV_BAR, OBSERVATORY, CROSSROADS) if location.encode() in avatar), None)
        if not area:
            raise ValueError("Unrecognized private fixture arrival")
        if area == SCAV_BAR and (animation_pass or wipe or not friendly_fire):
            raise ValueError("Use the Scav Bar fixture on its own to check guest purchases")
        runtime.write_json(shared / "crossroads-enabled.json",
                           {"enabled": True, "area": area, "friendly_fire": friendly_fire})
    elif not friendly_fire:
        raise ValueError("The friendly-fire check requires a Crossroads or Observatory build")
    if campaign:
        if not (source_checkout / "native/native_campaign_route.cpp.inc").is_file() or dock or encounter or wipe:
            raise ValueError("Use a standalone campaign check on a Dock build")
        runtime.write_json(shared / "campaign-enabled.json", {"enabled": True})
        if bounty:
            runtime.write_json(shared / "bounty-enabled.json", {"enabled": True})
    if (device_pass or glass_pass) and (
            not (shared / "crossroads-enabled.json").is_file() or area != CROSSROADS or
            stage_only or animation_pass or wipe or recovery_pair or combat_recovery or (device_pass and glass_pass)):
        raise ValueError("Use one of --device-pass or --glass-pass with a standalone live Crossroads pair")
    recovery_pair = recovery_pair or combat_recovery
    if recovery_pair and (not wipe or not (shared / "crossroads-enabled.json").is_file() or
                          area != CROSSROADS or stage_only or animation_pass):
        raise ValueError("The recovery pair requires a live Crossroads --wipe run")
    if animation_pass and (not review_video or stage_only or campaign or wipe or
                           not (source_checkout / "native/native_crossroads.cpp.inc").is_file()):
        raise ValueError("Use a standalone --review-video Crossroads pair to review animations")
    if wipe and not (shared / "crossroads-enabled.json").is_file():
        raise ValueError("The wipe check requires --crossroads or --observatory at build time")
    if encounter:
        runtime.write_json(shared / "encounter-enabled.json", {"enabled": True})
    if dock or encounter:
        runtime.write_json(shared / "dock-enabled.json", {"enabled": True})
    port = runtime.spare_udp_port()
    runtime.write_json(shared / "settings.json", {"campaign": name, "port": port})
    proof = {"verified": False, "wipe_check": wipe, "core_pair_verified": False, "stage_only": stage_only, "step": "stage",
             "recovery_pair": recovery_pair, "combat_recovery": combat_recovery, "device_pass": device_pass,
             "glass_pass": glass_pass,
             "friendly_fire": friendly_fire, "guest_first": guest_first, "animation_pass": animation_pass,
             "travel_guard": travel_guard, "settle_debt": settle_debt,
             "archive": str(archive), "archive_sha256": digest, "launches": 0, "pids": {},
             "campaign": name, "archive_files_restored": {}, "replica_files_restored": {}}
    profiles, processes, seats = {}, {}, {}
    review = Review(case, review_video)
    start = monotonic()
    print(case, flush=True)
    try:
        with ZipFile(archive) as bundle, ExitStack() as fixtures:
            qualify_bundle(bundle)
            for role, replica in replicas.items():
                work = case / role
                profile = profiles[role] = work / TITLE / "game-user"
                saves = profile / "Saved/SaveGames"
                saves.mkdir(parents=True)
                for source in stock:
                    shutil.copy2(source, saves / source.name)
                pins = fixtures.enter_context(stage_replica(replica, bundle, work, name, port, proof, source_checkout))
                assert pins == proof.setdefault("build", pins), "The two replicas received different builds"
            if resume:
                from native_campaign_live import copy_checkpoint
                copy_checkpoint(ISOLATED / "proof", resume, case, name)
                check_saved_pair(case / "host/campaigns" / name, profiles["host"], runtime.read_json(shared / "resume.json")["area"])
            if not stage_only:
                try:
                    if deadline is not None and (deadline - datetime.now(timezone.utc)).total_seconds() < 60:
                        raise TimeoutError("Less than 60 seconds remain for the pair")
                    proof["step"] = "launch"
                    review.start()
                    for role, replica in replicas.items():
                        process = processes[role] = smoke.launch_portable(
                            replica, profiles[role], rendered=True, review_video=review.enabled,
                            player_view=(encounter or (shared / "crossroads-enabled.json").is_file()) and role == "guest")
                        proof["launches"] += 1
                        proof["pids"][role] = process.pid
                    limit = ((deadline - datetime.now(timezone.utc)).total_seconds() - 20
                             if deadline is not None else None)
                    async with asyncio.timeout(limit):
                        for role, process in processes.items():
                            work = case / role
                            mailbox = await smoke.discover_mailbox(work / TITLE / "run/game-bridge", process)
                            selection = runtime.read_json(mailbox / embedded_startup.UNIFIED_FILE)
                            assert selection == {"schema": 1, "campaign": name, "bind": "127.0.0.1", "port": port}
                            seats[role] = Seat(
                                profiles[role], work / "campaigns" / name, work / "clients/local", port,
                                runtime.Bridge(mailbox, process),
                            )
                        if resume:
                            from native_campaign_live import run_campaign
                            if interrupt_guest and rejoin_only:
                                from native_campaign_live import rejoin
                                await rejoin(seats, shared, proof, review)
                                await replace_guest(seats, shared, proof, processes)
                            async def replace_in_dialogue():
                                await replace_guest(seats, shared, proof, processes)
                            await run_campaign(seats, shared, proof, review, ending_only=ending_only,
                                               rejoin_only=rejoin_only, dialogue_reconnect=(
                                                   replace_in_dialogue if interrupt_guest and ending_only else None))
                        else:
                            await play_pair(seats, shared, proof, review)
                finally:
                    review.mark("Stop" if proof["step"] == "complete" else "Failed at " + proof["step"])
                    proof["exit_before_cleanup"] = {role: process.poll() for role, process in processes.items()}
                    results = await asyncio.gather(*(runtime.stop_game(process) for process in processes.values()),
                                                   return_exceptions=True)
                    proof["processes_stopped"] = all(not isinstance(result, BaseException) for result in results)
                    if not proof["processes_stopped"]:
                        raise RuntimeError(f"Could not stop both private processes: {results}")
        if not stage_only:
            audit_events(case, proof)
            proof["checkpoint"] = check_saved_pair(seats["host"].campaign, profiles["host"], proof.get("recovered_map", proof["map"]))
            if not animation_pass and proof["map"] == CROSSROADS and "crossroads" in proof and not proof["crossroads_findings"]:
                log = (case / "guest/UE4SS.log").read_text(encoding="utf-8", errors="replace")
                if not glass_pass:
                    proof["guest_player_impact"] = verify_player_impact(proof, log)
                if device_pass:
                    proof["guest_tv_impact"] = verify_tv_impact(proof["tv_shot"], log)
        proof["verified"] = stage_only or (proof["step"] == "complete" and not proof.get("crossroads_findings"))
    except BaseException as error:
        proof["failure"] = f"{type(error).__name__}: {error}"
        raise
    finally:
        proof["single_player_saves_unchanged"] = all(
            {slot: sha for slot, sha in stock_save_hashes(profile).items() if slot.casefold() != "config.sav"} == immutable
            for profile in (stock_root, *profiles.values()))
        proof["verified"] = (proof["verified"] and proof["single_player_saves_unchanged"]
                             and proof["replica_files_restored"] == {"A": True, "B": True}
                             and proof["archive_files_restored"] == {"A": True, "B": True})
        proof["seconds"] = round(monotonic() - start, 2)
        result = case / "native-fresh-host-result.json"
        runtime.write_json(result, proof)
        print(result, flush=True)
        if review.enabled and proof["launches"]:
            try:
                proof["review"] = review.finish(proof)
            except Exception as error:
                proof["review"] = {"error": str(error)}
                print("Video review failed:", error, flush=True)
            runtime.write_json(result, proof)
    if not proof["verified"]:
        raise RuntimeError(f"The fresh-host route did not verify. See {result}")
    if review.enabled and "error" in proof["review"]:
        raise RuntimeError(proof["review"]["error"])


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--archive", type=Path, required=True)
    parser.add_argument("--sha256", required=True)
    parser.add_argument("--source", type=Path, default=runtime.REPO,
                        help="source checkout that matches the embedded fixture worker")
    parser.add_argument("--deadline", type=datetime.fromisoformat)
    parser.add_argument("--stage-only", action="store_true")
    parser.add_argument("--animation-pass", action="store_true", help="Exercise observer clips in both rendered games")
    parser.add_argument("--review-video", action="store_true", help="Record both private rendered views for visual review")
    steps = parser.add_mutually_exclusive_group()
    steps.add_argument("--rejoin-only", action="store_true", help="Verify saved character, wallet and redeemed bounty after a cold restart")
    steps.add_argument("--ending-only", action="store_true", help="Repeat the ending checks from a private Dock checkpoint")
    parser.add_argument("--resume", help="Cold-load a copy of a stopped private pair by its eight-digit case ID")
    parser.add_argument("--guest-first", action="store_true", help="Have the guest commit wipe choices first")
    parser.add_argument("--no-friendly-fire", action="store_true", help="Exercise hits with Friendly Fire off")
    parser.add_argument("--interrupt-guest", action="store_true",
                        help="Replace a guest during --rejoin-only or during Boatman dialogue in --ending-only")
    parser.add_argument("--travel-guard", action="store_true", help="Attempt the Dock exit without the guest first")
    parser.add_argument("--settle-debt", action="store_true", help="Test a debt-free escape on the disposable pair")
    parser.add_argument("--bounty", action="store_true", help="Exercise the shared Crossroads bounty in a fresh campaign")
    parser.add_argument("--campaign", action="store_true", help="Run a fresh campaign through the stock exits")
    parser.add_argument("--dock", action="store_true", help="Check guest power changes and worker identity in both games")
    parser.add_argument("--device-pass", action="store_true",
                        help="Crossroads delayed pickups, office latch and TV destruction")
    parser.add_argument("--glass-pass", action="store_true",
                        help="Check a guest melee hit on the acid bottle on the warehouse cupboard")
    parser.add_argument("--combat-recovery", action="store_true",
                        help="Include ammo handoff and the moving enemy in a focused recovery pair")
    parser.add_argument("--recovery-pair", action="store_true", help="Check friendly fire and divergent equipment recovery before ambient combat")
    parser.add_argument("--wipe", action="store_true", help="Finish the pair with a stock wipe and recovery")
    parser.add_argument("--encounter", action="store_true", help="Run Dock checks and a guest encounter")
    options = parser.parse_args()
    if options.guest_first and not options.wipe:
        parser.error("Use --guest-first with --wipe")
    if options.interrupt_guest and (not (options.rejoin_only or options.ending_only) or options.review_video):
        parser.error("Guest replacement requires --rejoin-only or --ending-only without video (one PID per view)")
    if options.travel_guard and options.resume:
        parser.error("Run the distance gate on a fresh pair")
    if options.settle_debt and options.rejoin_only:
        parser.error("Debt settlement requires an ending")
    if options.travel_guard or options.settle_debt:
        options.campaign = True
    if options.bounty:
        if options.resume:
            parser.error("Use a fresh campaign for --bounty")
        options.campaign = True
    if (options.ending_only or options.rejoin_only) and not options.resume:
        parser.error("An isolated restart requires --resume")
    if options.resume:
        options.campaign = True
    if options.stage_only and (options.review_video or options.dock or options.encounter or options.wipe or options.campaign):
        parser.error("Video review and Dock checks require live game processes")
    if options.deadline is not None and options.deadline.tzinfo is None:
        parser.error("--deadline must include a UTC offset")
    asyncio.run(verify(options.archive.resolve(strict=True), options.sha256,
                       source_checkout=options.source.resolve(strict=True),
                       stage_only=options.stage_only, deadline=options.deadline, review_video=options.review_video, dock=options.dock,
                       encounter=options.encounter, wipe=options.wipe, campaign=options.campaign, resume=options.resume, ending_only=options.ending_only,
                       bounty=options.bounty, rejoin_only=options.rejoin_only,
                       travel_guard=options.travel_guard, settle_debt=options.settle_debt, interrupt_guest=options.interrupt_guest,
                       friendly_fire=not options.no_friendly_fire, guest_first=options.guest_first,
                       animation_pass=options.animation_pass, recovery_pair=options.recovery_pair,
                       combat_recovery=options.combat_recovery, device_pass=options.device_pass, glass_pass=options.glass_pass))
