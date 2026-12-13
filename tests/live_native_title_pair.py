"""Verify native title Host and Direct IP Join in two existing private replicas."""

import argparse
import asyncio
from contextlib import ExitStack, contextmanager
import json
import os
from pathlib import Path, PurePosixPath
import re
import shutil
import subprocess
import sys
import uuid
from zipfile import ZipFile

REPO = Path(__file__).resolve().parents[1]
PROJECT = REPO.parents[1]
ISOLATED = PROJECT / "Runtime/GuestDoorResponsiveness"
sys.path.insert(0, str(REPO))
import live_portable_title_smoke as smoke
from live_resident_host_smoke import stock_save_hashes
from live_stock_creator_smoke import EDITOR, TUTORIAL, campaign, creator_action, events, installed_probe
from live_stock_pause_exit_smoke import stock_pause
from live_unified_title_smoke import Seat, bound_pawn
from tools.silverfish import embedded_startup, resident_avatar, runtime
from tools.silverfish.title_session import STATUS_FILE
from tools.silverfish.udp_ownership import owns_udp_port, verify_loopback_socket


@contextmanager
def apply_archive(game: Path, bundle: ZipFile, restoration: dict, *, qualify=smoke.qualify_release):
    if game not in (ISOLATED / "A", ISOLATED / "B") or game.resolve(strict=True) != game:
        raise ValueError("Use the existing project-local A and B replicas")
    metadata = {runtime.PORTABLE_STAGE_MANIFEST.as_posix(), "SilverFish/Silverfish-Coop-README.txt"}
    changed, created, targets = {}, [], set()
    try:
        for member in bundle.infolist():
            relative = PurePosixPath(member.filename)
            if (not relative.parts or relative.as_posix() != member.filename or relative.is_absolute()
                    or ".." in relative.parts or "\\" in member.filename or ":" in member.filename
                    or member.is_dir() or relative.name.casefold() == runtime.SHIPPING.name.casefold()
                    or not (relative.parts[:3] == ("SilverFish", "Binaries", "Win64")
                            or relative.as_posix() in metadata)):
                raise ValueError(f"Unexpected pinned archive entry {member.filename}")
            target = game.joinpath(*relative.parts)
            if str(target).casefold() in targets or target.resolve() != target:
                raise ValueError(f"Repeated or redirected archive entry {target}")
            targets.add(str(target).casefold())
            data = bundle.read(member)
            original = None
            if os.path.lexists(target):
                identity = smoke.install_stage._ordinary(target)
                original = target.read_bytes()
                if original == data:
                    continue
                if identity.st_nlink != 1:
                    raise ValueError(f"The archive would modify a shared file {target}")
            else:
                parent, missing = target.parent, []
                while not os.path.lexists(parent):
                    missing.append(parent)
                    parent = parent.parent
                smoke.install_stage._ordinary(parent, directory=True)
                for directory in reversed(missing):
                    directory.mkdir()
                    created.append(directory)
            changed[target] = original
            target.write_bytes(data)
        yield qualify(game, None)
    finally:
        for target, original in changed.items():
            assert target.is_relative_to(game) and target.resolve() == target, target
            if original is None:
                target.unlink(missing_ok=True)
            else:
                target.write_bytes(original)
        for directory in reversed(created):
            assert directory.is_relative_to(game) and directory.resolve() == directory, directory
            directory.rmdir()
        assert all(not os.path.lexists(target) if original is None else target.read_bytes() == original
                   for target, original in changed.items())
        restoration[game.name] = True


def launch_title(game: Path, profile: Path):
    image = game / runtime.SHIPPING
    smoke.install_stage._ordinary(image)
    environment = {name: value for name, value in os.environ.items()
                   if not name.upper().startswith("SILVERFISH_COOP_")}
    environment["SILVERFISH_COOP_NATIVE_TITLE_FORMS"] = "1"
    arguments = subprocess.list2cmdline([str(image)]) + (
        f' -SilverfishCoopIsolated -userdir="{profile}" -unattended -NoSplash -windowed -nullrhi'
        " -RenderOffScreen -nosteam -nosound -ResX=640 -ResY=480"
        " -ini:Input:[/Script/Engine.InputSettings]:DefaultViewportMouseCaptureMode=NoCapture,"
        "[/Script/Engine.InputSettings]:DefaultViewportMouseLockMode=DoNotLock"
    )
    startup = subprocess.STARTUPINFO()
    startup.dwFlags |= subprocess.STARTF_USESHOWWINDOW
    startup.wShowWindow = subprocess.SW_HIDE
    return smoke.GameProcess(arguments, executable=image, cwd=image.parent, env=environment, startupinfo=startup)


async def read_until(path: Path, seat: Seat, matches, *, timeout=90):
    process = seat.bridge.process
    deadline = asyncio.get_running_loop().time() + timeout
    frame = {}
    while asyncio.get_running_loop().time() < deadline:
        if process.poll() is not None:
            raise RuntimeError(f"Game PID {process.pid} exited before {path} ({process.returncode})")
        try:
            frame = runtime.read_json(path, limit=8_388_608)
        except (FileNotFoundError, PermissionError):
            pass
        else:
            if matches(frame):
                return frame
            if frame.get("verified") is False or frame.get("state") in {"failed", "cleanup_unverified"}:
                raise AssertionError((str(path), frame))
        await asyncio.sleep(.1)
    game = frame.get("game", {})
    raise TimeoutError(f"PID {process.pid} did not reach the expected {path}: "
                       f"{frame.get('state')}, {game.get('map')}, {frame.get('stop_reason')}")


def native_pawn(name) -> bool:
    return isinstance(name, str) and name.startswith(f"Player_FP_C {TUTORIAL}.Tut_Dock_P:PersistentLevel.")


async def play_pair(host: Seat, guest: Seat, shared: Path, proof: dict, *, exercise_exit: bool):
    host_status = host.campaign / "run/status.json"
    guest_status = guest.client / "run/status.json"
    host_pid, guest_pid = (seat.bridge.process.pid for seat in (host, guest))
    creating = await read_until(host_status, host, lambda frame:
                                frame.get("state") == "character_creation"
                                and frame.get("game", {}).get("map") == EDITOR
                                and frame["game"].get("native_stock_creator", {}).get("state") == "creating")
    assert creating["pid"] == host_pid and not owns_udp_port(host_pid, host.port), creating
    assert await creator_action(host, "observe") == "page=0"
    for action, expected in (("preset", "page=4"), ("next", "page=3"), ("finish", "stock_finish_invoked")):
        assert await creator_action(host, action) == expected, action
    hosted = await read_until(host_status, host, lambda frame: frame.get("state") == "hosting"
                              and frame.get("game", {}).get("map") == TUTORIAL
                              and frame["game"].get("native_stock_creator", {}).get("state") == "verified")
    assert hosted["pid"] == host_pid and hosted["generation"] == creating["generation"]
    assert hosted["game"]["save_scope"] == creating["game"]["save_scope"]
    assert hosted["endpoint"] == {"address": "127.0.0.1", "port": host.port}
    assert hosted["game"]["server_connection"] is False
    assert native_pawn(hosted["game"]["pawns"]["local"]["name"]), hosted["game"]["pawns"]
    verify_loopback_socket(host_pid, host.port)
    runtime.write_json(shared / "host-ready.json",
                       {"pid": host_pid, "campaign": host.campaign.name, "port": host.port, "map": TUTORIAL})
    proof["host_creator"] = hosted["game"]["native_stock_creator"]
    print("Host completed stock character creation and owns the Direct IP endpoint", flush=True)

    host_input, guest_input, joined = await asyncio.gather(
        read_until(shared / "host-title-input.json", host, lambda frame: frame.get("verified") is True),
        read_until(shared / "guest-title-input.json", guest, lambda frame: frame.get("verified") is True, timeout=125),
        read_until(guest_status, guest, lambda frame: frame.get("state") == "connected"
                   and frame.get("gameplay_fresh") is True, timeout=125),
    )
    for reply, pid in ((host_input, host_pid), (guest_input, guest_pid)):
        assert (reply["pid"], reply["campaign"], reply["port"]) == (pid, host.campaign.name, host.port), reply
        assert reply["title_tsv_absent"] is True, reply
    assert guest_input["host_pid"] == host_pid and joined["pid"] == guest_pid, (guest_input, joined["pid"])
    assert guest_input["open_host_no_password_prompt"] is True, guest_input
    character = guest_input["character_id"]
    assert str(uuid.UUID(character)) == character == joined["character_id"], (guest_input, joined["character_id"])
    game = joined["game"]
    assert game["map"] == TUTORIAL and game["save_scope"] == uuid.UUID(character).hex, game["map"]
    assert game["server_connection"] is True and native_pawn(game["pawns"]["local"]["name"]), game["pawns"]
    guest_port = joined["unreal_local_port"]
    assert guest_port != host.port
    verify_loopback_socket(guest_pid, guest_port)

    def matching_host_member(frame):
        players = frame.get("gameplay", {}).get("players", {})
        return (frame.get("state") == "hosting" and frame.get("game", {}).get("map") == TUTORIAL
                and native_pawn(bound_pawn(frame, character))
                and sum(player.get("character_id") == character for player in players.values()) == 1)

    paired = await read_until(host_status, host, lambda frame:
                              matching_host_member(frame) and resident_avatar.local_row(frame["game"]) is not None,
                              timeout=25)
    assert paired["pid"] == host_pid and paired["generation"] == hosted["generation"]
    host_game = paired["game"]
    host_look = resident_avatar.local_row(host_game)
    host_player, host_revision = resident_avatar.decode_row(host_look)
    campaign_scope = host_game["save_scope"]
    assert host_game[resident_avatar.LOCAL]["scope"][:3] == [campaign_scope] * 3

    def sees_host_appearance(frame):
        if frame.get("state") != "connected" or frame.get("character_id") != character:
            return False
        rows = resident_avatar.guest_rows(frame.get("gameplay", {}).get(resident_avatar.FRAME),
                                          TUTORIAL, paired["zone_epoch"])
        return bool(rows) and any(
            player == host_player and revision >= host_revision
            for player, revision in map(resident_avatar.decode_row, rows)
        )

    await read_until(guest_status, guest, sees_host_appearance, timeout=15)
    proof["fresh_host_appearance_received"] = True
    profile = campaign(host)["characters"][character]
    assert profile["name"] == guest_input["character_name"], profile["name"]
    assert profile["state"]["creator_appearance"] and profile["state"]["creator_profile"], profile["state"]
    assert all(seat.bridge.process.poll() is None for seat in (host, guest)) and host_pid != guest_pid
    proof.update(core_pair_verified=True, host=host_input, guest=guest_input, map=TUTORIAL,
                 host_peer_pawn=bound_pawn(paired, character), guest_local_pawn=game["pawns"]["local"]["name"],
                 host_port=host.port, guest_unreal_port=guest_port)
    print("Both games entered Tutorial Dock and agreed on the guest's native pawn and character ID", flush=True)

    if exercise_exit:
        for action in ("open", "prompt", "confirm"):
            await stock_pause(guest.bridge, action)
        departed = await read_until(guest_status, guest, lambda frame: frame.get("state") == "stopped", timeout=30)
        assert departed.get("stop_reason") == "guest_left", departed
        await read_until(guest.bridge.directory / STATUS_FILE, guest,
                         lambda frame: frame.get("state") == "offered"
                         and frame.get("actions") == ["host", "join"], timeout=22)
        assert not owns_udp_port(guest_pid, guest_port)
        proof["guest_returned_to_title"] = True
        revision = campaign(host)["revision"]
        # Tutorial Dock offers Exit to Menu. Co-op checkpoints this confirmed host exit.
        for action in ("open", "running", "prompt", "confirm"):
            await stock_pause(host.bridge, action)
        closed = await read_until(host_status, host, lambda frame: frame.get("state") == "stopped", timeout=30)
        assert closed.get("stop_reason") == "host_session_ended", closed
        receipt, = events(host.campaign / "run", closed["generation"], "stock_pause_exit")
        assert (receipt["reason"], receipt["result"]) == ("quit_to_menu", "ok"), receipt
        saved = campaign(host)
        assert saved["revision"] > revision and saved["world"]["native_host_save"]["map"] == TUTORIAL
        await read_until(host.bridge.directory / STATUS_FILE, host,
                         lambda frame: frame.get("state") == "offered"
                         and frame.get("actions") == ["host", "join"], timeout=22)
        assert not owns_udp_port(host_pid, host.port)
        proof["host_return_and_checkpoint"] = {"reason": receipt["reason"], "revision": saved["revision"]}
        proof["stock_pause_returned_both_titles"] = True

    assert all(seat.bridge.process.poll() is None for seat in (host, guest))
    assert (host.bridge.process.pid, guest.bridge.process.pid) == (host_pid, guest_pid) and host_pid != guest_pid
    proof["same_processes"] = True


async def verify(archive: Path, digest: str, *, exercise_exit: bool):
    if not re.fullmatch(r"[0-9a-f]{64}", digest) or runtime._file_sha256(archive) != digest:
        raise ValueError("The private release archive does not match the pinned SHA-256")
    stock_root = ISOLATED / "title-stock-baseline"
    stock = sorted((stock_root / "Saved/SaveGames").glob("*.sav"))
    immutable = {name: value for name, value in stock_save_hashes(stock_root).items()
                 if name.casefold() != "config.sav"}
    if not immutable:
        raise ValueError("The project-local stock save baseline is missing")
    for source in stock:
        smoke.install_stage._ordinary(source)

    token = uuid.uuid4().hex[:8]
    name = "native-title-pair-" + token
    case = ISOLATED / "proof" / ("native-title-live-pair-" + token)
    shared = case / "pair"
    shared.mkdir(parents=True)
    port = runtime.spare_udp_port()
    runtime.write_json(shared / "settings.json", {"campaign": name, "port": port})
    print(case, flush=True)
    proof = {"verified": False, "core_pair_verified": False, "archive_sha256": digest, "launches": 0,
             "campaign": name, "stock_pause_requested": exercise_exit, "replica_files_restored": {}}
    profiles, processes = {}, {}
    try:
        with ZipFile(archive) as bundle, ExitStack() as fixtures:
            replicas = {"host": ISOLATED / "A", "guest": ISOLATED / "B"}
            releases = {role: fixtures.enter_context(apply_archive(game, bundle, proof["replica_files_restored"]))
                        for role, game in replicas.items()}
            fixtures.enter_context(installed_probe(replicas["host"]))
            if len({release.manifest_sha256 for release in releases.values()}) != 1:
                raise ValueError("Host and guest staged different worker package revisions")
            proof["runtime_manifest_sha256"] = releases["host"].manifest_sha256
            try:
                for role, release in releases.items():
                    title = case / role / release.title_directory
                    profile = profiles[role] = title / "game-user"
                    saves = profile / "Saved/SaveGames"
                    saves.mkdir(parents=True)
                    for source in stock:
                        shutil.copy2(source, saves / source.name)
                    assert all(stock_save_hashes(profile).get(slot) == sha for slot, sha in immutable.items())
                    processes[role] = launch_title(replicas[role], profile)
                    proof["launches"] += 1

                seats = {}
                for role, release in releases.items():
                    work, process = case / role, processes[role]
                    mailbox = await smoke.discover_mailbox(work / release.title_directory / "run/game-bridge", process)
                    assert runtime.read_json(mailbox / embedded_startup.UNIFIED_FILE) == release.selection
                    seats[role] = Seat(profiles[role], work / "campaigns" / name,
                                       work / "clients" / release.title_directory.name, port,
                                       runtime.Bridge(mailbox, process))
                await play_pair(seats["host"], seats["guest"], shared, proof, exercise_exit=exercise_exit)
            finally:
                outcomes = await asyncio.gather(*(runtime.stop_game(process) for process in processes.values()),
                                                return_exceptions=True)
                for outcome in outcomes:
                    if isinstance(outcome, BaseException):
                        raise outcome
        assert proof["launches"] == 2
        proof["verified"] = True
    except BaseException as error:
        proof["failure"] = str(error)
        raise
    finally:
        proof["single_player_saves_unchanged"] = all(
            {slot: sha for slot, sha in stock_save_hashes(profile).items() if slot.casefold() != "config.sav"}
            == immutable for profile in (stock_root, *profiles.values()))
        proof["verified"] = (proof["verified"] and proof["single_player_saves_unchanged"]
                             and proof["replica_files_restored"] == {"A": True, "B": True})
        runtime.write_json(case / "native-title-live-pair-verification.json", proof)
        assert proof["single_player_saves_unchanged"], "A copied single-player campaign save changed"


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--archive", type=Path, required=True)
    parser.add_argument("--sha256", required=True)
    parser.add_argument("--exercise-exit", action="store_true", help="Also drive the stock co-op Pause fixture")
    arguments = parser.parse_args()
    asyncio.run(verify(arguments.archive.resolve(strict=True), arguments.sha256, exercise_exit=arguments.exercise_exit))
