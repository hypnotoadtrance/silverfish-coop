"""Exercise the ordinary resident guest lane with the co-op Lua module disabled."""

import asyncio
from contextlib import asynccontextmanager
from hashlib import file_digest, sha256
import os
import re
import uuid

from tools.silverfish import direct_ip, link, native_guest_clock, native_host_save, runtime, service
from tools.silverfish.control import Control
from tools.silverfish.embedded_engine import EmbeddedEngine, assert_private_saved_tree
from tools.silverfish.guest_weapon_profiles import FIREARMS, NINE_MM_BALL
from tools.silverfish.title_handoff import _isolated_stock_title
from tools.silverfish.travel import OBSERVATORY


RESULT = "native-resident-guest-no-lua.json"
PROGRESS = "native-resident-guest-no-lua-progress.json"
REQUEST = "native-resident-guest-no-lua-host.json"
OBSERVATION = "native-resident-guest-no-lua-observation.json"
HOST_OBSERVED = "native-resident-guest-no-lua-host-observed.json"
PREFIX = "native-resident-guest-"
STEPS = ("initial", "held", "rejoin", "released", "second", "second_released")
CLOCK_MINUTE = {"initial": 6 * 60 + 17, "rejoin": 13 * 60 + 42, "second": 21 * 60 + 5}
HEALTH_REFUSED = "The connected guest health view refused the sample"
RELOAD_FIXTURE = "native-guest-reload-input-fixture"
RELOAD_ACTION = "native-guest-weapon-reload"
RELOAD_PROJECTION = "native_guest_reload_projection"
RELOAD_STEPS = ("reload_seed", "reload_armed", "reload_checked")
INVENTORY_STEPS = ("inventory_seed", "inventory_armed", "inventory_checked", "inventory_rejoin_checked")
INVENTORY_EVENT = "native_guest_inventory_bootstrapped"
RUSTY_PISTOL = next(profile.path for profile in FIREARMS if profile.kind == "rusty-pistol")


@asynccontextmanager
async def running_client(client):
    task = asyncio.create_task(client.run())
    failure = None
    try:
        yield task
    except BaseException as error:
        failure = error
        raise
    finally:
        task.cancel()
        try:
            await task
        except asyncio.CancelledError:
            pass
        except Exception as error:
            if failure is None:
                raise
            if error is not failure:
                failure.add_note(f"The ordinary guest worker also failed: {error}")


async def wait_worker(worker, read, label):
    async with asyncio.timeout(6):
        while True:
            if worker.done():
                worker.result()
                raise AssertionError(f"The ordinary guest worker stopped before {label}")
            if result := read():
                return result
            await asyncio.sleep(.025)


async def stock_reload_event(client, worker, area, pawn):
    press = await client.bridge.command(RELOAD_FIXTURE, pawn, timeout=2)
    stock = press["native_guest_reload_fixture"]
    assert (stock["map"], stock["pawn"], stock["stock_wrappers"]) == (area, pawn, 2), stock
    sequence = stock["sequence"]

    def reload_receipt():
        return next((row for row in client.control._event_tail(64) if row.get("sequence") == sequence
                     and row["event"] in ("native_guest_reload_input", "native_guest_reload_input_rejected")), None)

    event = await wait_worker(worker, reload_receipt, "the reload receipt")
    assert event["event"] == "native_guest_reload_input" and event["input_source"] == "memory_input", event
    return stock, event


def bootstrap_stock_rows(body, weapon, reserve):
    header, *items = body.decode("utf-8").splitlines()
    tag, backpack_count, equipment_count, selector, populated = header.split("\t")
    backpack_count, equipment_count, selector, populated = map(int, (
        backpack_count, equipment_count, selector, populated))
    assert tag == "inventory-layout" and populated == len(items) and 0 <= selector < equipment_count, header
    matched = {}
    for item in items:
        kind, source, index, guid, class_path, serialized = item.split("\t", 5)
        assert kind == "item", kind
        if guid in (weapon, reserve):
            assert guid not in matched, guid
            matched[guid] = source, int(index), class_path, serialized
    assert set(matched) == {weapon, reserve}, list(matched)
    source, slot, class_path, pistol = matched[weapon]
    assert (source, slot, class_path) == ("equipment", selector, RUSTY_PISTOL)
    assert "DataStruct_30_7A0DD7674F2FE505BF65209B6B2BCA59" in pistol and "WeaponData_Struct" in pistol
    assert "9mm_Ball" in pistol and re.search(r"\bAmmo_6_4B455DAC4579E0B5AA2B1794FFE3E788=7\b", pistol)
    source, index, class_path, ammo = matched[reserve]
    assert source == "backpack" and class_path == NINE_MM_BALL.item_path and 0 <= index < backpack_count
    assert re.search(r"\bAmmo_6_4B455DAC4579E0B5AA2B1794FFE3E788=9\b", ammo)
    return {"weapon_guid": weapon, "weapon_index": selector, "reserve_guid": reserve, "reserve_index": index}


def save_fingerprint(profile, campaign=None):
    """Detect changes or same-content rewrites to any game save during the input."""
    saved = profile / "Saved" / "SaveGames"
    assert saved.is_dir() and saved.resolve(strict=True) == saved, saved
    candidates = [path for path in saved.rglob("*.sav") if path.name != "Config.sav"]
    if campaign is not None:
        checkpoint = campaign / "save"
        candidates.extend(path for path in (checkpoint / "campaign.json", checkpoint / "campaign.previous.json")
                          if path.is_file())
        assert checkpoint / "campaign.json" in candidates, checkpoint
    fingerprints = {}
    for path in candidates:
        assert path.is_file() and path.resolve(strict=True) == path, path
        with path.open("rb") as stream:
            fingerprints[path] = (path.stat().st_mtime_ns, file_digest(stream, "sha256").hexdigest())
    assert fingerprints
    return fingerprints


def workspace_for(mailbox):
    if len(mailbox.parents) <= 6:
        raise ValueError("Use the isolated guest workspace")
    work = mailbox.parents[4]
    if (work.name != "ordinary-guest-cold" or work.parent.name != "guest"
            or not re.fullmatch(r"ordinary-guest-[0-9a-f]{8}", work.parent.parent.name)
            or not (work.parent.parent / "pair").is_dir()
            or work.parent.parent.resolve(strict=True) != work.parent.parent):
        raise ValueError("Use the isolated guest workspace")
    return work


async def read_event(path, matches, *, timeout=25):
    async with asyncio.timeout(timeout):
        while True:
            try:
                result = runtime.read_json(path, limit=8192)
            except (FileNotFoundError, PermissionError):
                pass
            else:
                if matches(result):
                    return result
            await asyncio.sleep(.05)


async def verify(title, progress):
    mailbox = title.bridge.directory
    work = workspace_for(mailbox)
    shared = work.parent.parent / "pair"
    saved = title.profile / "Saved"
    assert_private_saved_tree(title.profile)
    assert os.environ.get("SILVERFISH_COOP_NATIVE_GUEST_CLOCK") == "1", "Enable the stock guest clock for this proof"
    guest_directory = work / "clients" / title.session_directory.name
    guest_directory.mkdir(parents=True, exist_ok=True)
    assert guest_directory.resolve(strict=True) == guest_directory
    request = await read_event(shared / REQUEST, lambda row: True, timeout=45)
    assert set(request) in ({"port"}, {"port", "reload_workflow"}, {"port", "inventory_bootstrap"}), request
    assert type(request["port"]) is int and 1 <= request["port"] <= 65535, request
    full_reload = request.get("reload_workflow", False)
    inventory_bootstrap = request.get("inventory_bootstrap", False)
    assert type(full_reload) is bool and type(inventory_bootstrap) is bool, request
    build = service.staged_build(work)
    connection = await direct_ip.connect(guest_directory, "127.0.0.1", request["port"], "", build, service.PROTOCOL)
    profile = connection.session()
    assert profile["native_zones"] is True
    check_errors = {}
    progress["check_errors"] = check_errors
    inventory_proof = {}

    def record_check_error(key, error):
        detail = "\n".join((str(error), *getattr(error, "__notes__", ())))
        check_errors[key] = {"type": type(error).__name__, "detail": detail[:1024]}
        runtime.write_json(mailbox / PROGRESS, {"pid": title.pid, **progress})

    async def watch(label, **fields):
        progress["step"] = label
        runtime.write_json(shared / OBSERVATION, {"step": label, "pid": title.pid, **fields})
        reply = await read_event(shared / HOST_OBSERVED,
                                 lambda row: (row.get("step"), row.get("pid")) == (label, title.pid))
        if "error" in reply:
            raise AssertionError(f"Host watcher failed at {label}: {reply['error']}")
        return reply

    async def project_clock(bridge, frame, scope, epoch, pawn, label):
        progress["step"] = "clock_" + label
        action, key = native_guest_clock.APPLY, native_guest_clock.KEY
        assert key not in frame, frame.get(key)
        area = frame["map"]
        sequence = 1
        milliseconds = CLOCK_MINUTE[label] * 60_000
        identity = {"map": area, "pawn": pawn, "epoch": epoch, "sequence": sequence,
                    "milliseconds": milliseconds}

        def matches(row):
            return all(row.get(field) == value for field, value in identity.items())

        receipt = await bridge.command(action, epoch, str(sequence), area, str(milliseconds), timeout=2)
        assert receipt["ack"]["message"] == "authenticated guest clock projection armed", receipt
        assert receipt["native_guest_clock_snapshot_sequence"] >= frame["sequence"] and matches(receipt[key]), receipt
        drawn = await bridge.command(native_guest_clock.FIXTURE, epoch, str(sequence), area, str(milliseconds), timeout=2)
        projected, widget = drawn[key], drawn["native_guest_clock_widget"]
        hours, minutes = divmod(CLOCK_MINUTE[label], 60)
        assert matches(projected) and projected["state"] == "projected" and projected["calls"] >= 1, drawn
        assert f"{hours:02d}:{minutes:02d}" in widget["text"], drawn
        async with asyncio.timeout(1.5):
            while True:
                status = bridge.snapshot()
                if (status is not None and (published := status.get(key)) is not None
                        and published["calls"] >= projected["calls"]):
                    break
                await asyncio.sleep(.025)
        assert bridge.status_source == "memory" and matches(published), status
        assert status["sequence"] >= receipt["native_guest_clock_snapshot_sequence"], status
        assert (status["state"], status["map"], status["save_scope"], status["pawns"]["local"]["name"]) == (
            "connected", area, scope.id, pawn), status
        assert published["state"] == "projected", published

        refusals = {}
        for kind, wrong_epoch, wrong_sequence, expected in (
            ("stale_sequence", epoch, sequence, "guest_clock_frame_stale_or_wrong_epoch"),
            ("wrong_visit", uuid.uuid4().hex, sequence + 1, "guest_clock_exact_client_unavailable"),
        ):
            try:
                await bridge.command(action, wrong_epoch, str(wrong_sequence), area, str(milliseconds + 60_000), timeout=2)
            except RuntimeError as error:
                assert str(error) == expected, (kind, error)
                refusals[kind] = expected
            else:
                raise AssertionError(f"The native clock accepted {kind}")
        return {"reported": published, "widget": widget, "status_sequence": status["sequence"], "refusals": refusals}

    async def require_health_refusal(bridge, identity, health, maximum):
        try:
            await bridge.command(runtime.GUEST_HEALTH_PROJECT, *identity, str(health), str(maximum), timeout=2)
        except RuntimeError as error:
            assert str(error) == HEALTH_REFUSED, error
        else:
            raise AssertionError("The native health projection accepted a different guest identity")

    async def project_health(client, scope, label, area, pawn):
        progress["step"] = "health_" + label
        bridge = client.bridge
        identity = area, client.host_session, client.zone_epoch, scope.id, pawn
        try:
            frame = await bridge.wait_for(lambda game: game.get("native_client_damage", {}).get("pawn") == pawn, timeout=4)
        except TimeoutError as error:
            frame = bridge.snapshot() or {}
            raise AssertionError(f"Guest health did not bind in {frame.get('state')}: {frame.get('diagnostic', bridge.status_error)}") from error
        assert frame["native_client_damage"]["dead"] is False and frame["save_scope"] == scope.id, frame
        local = frame["pawns"]["local"]
        original, maximum = local["health"], local["max_health"]
        assert 2 < original <= maximum and local["name"] == pawn, local

        async def set_health(value):
            reply = await bridge.command(runtime.GUEST_HEALTH_PROJECT, *identity, str(value), str(maximum), timeout=2)
            assert reply[runtime.GUEST_HEALTH_REPLY] and (reply["map"], reply["save_scope"], reply["pawn"]) == (
                area, scope.id, pawn), reply
            assert abs(reply["health"] - value) <= .0001 and reply["max_health"] == maximum, reply
            return reply

        requested = original - min(10, original / 4)
        await require_health_refusal(bridge, (area, client.host_session, uuid.uuid4().hex, scope.id, pawn), requested, maximum)
        await require_health_refusal(bridge, (*identity[:-1], pawn + "_wrong"), requested, maximum)
        applied = await set_health(requested)
        samples = []

        def observe_projection(game):
            member = game.get("pawns", {}).get("local", {})
            sequence, sampled = game.get("sequence", 0), member.get("health")
            if sequence <= applied["sequence"] or (not isinstance(sampled, (int, float))
                    or game.get("save_scope") != scope.id or member.get("name") != pawn):
                return False
            if not samples or sequence > samples[-1][0]:
                samples.append((sequence, sampled))
            # The stock pawn can regenerate between the verified command and this later frame.
            return requested - .0001 <= sampled < original

        try:
            try:
                changed = await bridge.wait_for(observe_projection, timeout=1, interval=.015)
            except TimeoutError as error:
                raise AssertionError(f"Health receipt applied {applied['health']} from {original}, "
                                     f"then sampled {samples[:4]} through {samples[-2:]}") from error
        finally:
            restored = await set_health(original)
        return {"identity": identity, "applied": applied["health"], "restored": restored["health"], "maximum": maximum,
                "independent_readback": changed["pawns"]["local"]["health"], "wrong_visit_and_pawn_refused": True}

    async def reload_test_item(bridge, action, *fields):
        prefix = bridge.directory / "native-guest-reload-seed"
        request = uuid.uuid4().hex
        payload = "\t".join((request, action, *fields))
        runtime.write_text(prefix.with_name(prefix.name + "-command.tsv"), payload, newline="")
        answer = prefix.with_name(prefix.name + "-reply.tsv")
        async with asyncio.timeout(6):
            while True:
                try:
                    row = answer.read_text(encoding="utf-8").strip().split("\t", 2)
                except (FileNotFoundError, PermissionError):
                    row = ()
                if len(row) == 3 and row[0] == request:
                    assert row[1] == "ok", row[2]
                    return row[2]
                await asyncio.sleep(.025)

    async def project_reload(bridge, frame, label, pawn):
        progress["step"] = "reload_" + label
        area = frame["map"]
        seed = await reload_test_item(bridge, "seed")
        assert re.fullmatch(r"[a-fA-F0-9]{32}", seed), seed
        try:
            def selected(game):
                equipment = game.get("native_guest_equipment_selection", {})
                return (equipment.get("map"), equipment.get("pawn"), equipment.get("guid", "").casefold()) == (
                    area, pawn, seed.casefold())

            equipped = await bridge.wait_for(selected, timeout=3)
            try:
                await bridge.command(RELOAD_FIXTURE, pawn + "_other", timeout=2)
            except RuntimeError as error:
                assert "native_guest_reload_fixture_scope_unavailable" in str(error), error
            else:
                raise AssertionError("The stock reload fixture accepted a different local pawn")

            receipt = await bridge.command(RELOAD_FIXTURE, pawn, timeout=2)
            status, intent = receipt["native_guest_reload_fixture"], receipt["native_guest_reload_intent"]
            assert receipt["ack"]["message"] == "stock guest reload input verified"
            assert (status["map"], status["pawn"], status["stock_wrappers"]) == (area, pawn, 2), status
            assert status["sequence"] == intent["sequence"] and intent["guid"].casefold() == seed.casefold(), receipt
            assert (intent["map"], intent["pawn"], intent["barrel"]) == (area, pawn, "primary"), intent

            queued = bridge.take_guest_reload_input(area, pawn)
            assert queued is not None and type(queued["captured_ms"]) is int and queued["captured_ms"] > 0, queued
            assert {key: queued[key] for key in intent} == intent, queued
            assert bridge.take_guest_reload_input(area, pawn) is None
        finally:
            await reload_test_item(bridge, "clear")
        after = await bridge.wait_for(lambda game: game.get("sequence", 0) > receipt["sequence"]
                                      and "native_guest_reload_intent" not in game
                                      and "native_guest_equipment_selection" not in game, timeout=2)
        assert after["pawns"]["local"]["name"] == pawn
        return {"wrappers": status["stock_wrappers"], "intent": queued, "cleared_on_holster": True,
                "equipment": equipped["native_guest_equipment_selection"]}

    async def reload_stock_workflow(client, frame, scope, pawn):
        bridge = client.bridge
        area = frame["map"]
        attempt = uuid.uuid4().hex
        identity = {"id": attempt, "scope": scope.id, "session": client.host_session,
                    "visit": client.zone_epoch, "map": area, "pawn": pawn}
        prepared = await watch(RELOAD_STEPS[0], **identity)
        assert prepared["id"] == attempt and prepared["scope"] == scope.id, prepared
        guid, reserve = prepared["weapon_guid"], prepared["reserve_guid"]
        assert all(re.fullmatch(r"[0-9A-F]{32}", value) for value in (guid, reserve)) and guid != reserve
        host_pawn = prepared["host_pawn"]
        assert host_pawn.startswith(f"Player_FP_C {area}.") and host_pawn != pawn, prepared
        assert (prepared["rounds"], prepared["reserve"]) == (7, 9), prepared

        async def authenticated(action, target, operation=None):
            return await client.gameplay_action(action, operation or uuid.uuid4().hex, target)

        equipped = (await authenticated("native-guest-weapon-equip", guid))["native_guest_weapon"]
        assert (equipped["pawn"], equipped["map"], equipped["guid"], equipped["actor_ammo"],
                equipped["stored_ammo"]) == (host_pawn, area, guid, 7, 7), equipped
        local_guid = await reload_test_item(bridge, "canonical", scope.id, guid, reserve)
        worker = None
        failure = None
        try:
            assert local_guid == guid, local_guid

            def exact_equipment(status):
                selected = status.get("native_guest_equipment_selection", {})
                return (selected.get("map"), selected.get("pawn"), selected.get("guid")) == (area, pawn, guid)

            await bridge.wait_for(exact_equipment, timeout=3)
            try:
                await bridge.command(RELOAD_FIXTURE, pawn, reserve, timeout=2)
            except RuntimeError as error:
                assert "reload_fixture" in str(error), error
            else:
                raise AssertionError("The reload fixture treated the reserve GUID as the selected pistol")
            prepared_payload = await bridge.command(RELOAD_FIXTURE, pawn, guid, timeout=2)
            assert prepared_payload["ack"]["message"] == "stock guest reload fixture payload prepared"
            assert await reload_test_item(bridge, "read") == "7,7,9"
            armed = await watch(RELOAD_STEPS[1], **identity)
            assert (armed["id"], armed["weapon_guid"], armed["reserve_guid"]) == (attempt, guid, reserve), armed
            local_saves = save_fingerprint(title.profile)

            worker = asyncio.create_task(client.run())
            async with asyncio.timeout(5):
                while client.gameplay.get("native_equipped_weapon", {}).get("guid") != guid:
                    if worker.done():
                        worker.result()
                        raise AssertionError("The guest worker stopped before the reload")
                    await asyncio.sleep(.02)

            stock, match = await stock_reload_event(client, worker, area, pawn)
            sequence = stock["sequence"]
            receipt = match["native_guest_weapon"]
            assert (receipt["map"], receipt["pawn"], receipt["guid"], receipt["before"], receipt["after"],
                    receipt["reserve_before"], receipt["reserve_after"]) == (area, host_pawn, guid, 7, 8, 9, 8), receipt
            operation = match["operation_id"]
            assert re.fullmatch(r"[0-9a-f]{32}", operation), match
            native = match.get(RELOAD_PROJECTION)
            refused = next((entry for entry in reversed(client.control._event_tail(64))
                            if entry["event"] == "native_guest_reload_projection_unavailable"
                            and entry.get("operation_id") == operation), None)
            diagnosis = {"operation": operation, "input_sequence": sequence, "canonical": receipt,
                         "projection": native, "projection_refusal": refused}
            progress["reload_diagnostic"] = diagnosis
            try:
                diagnosis["local_stock"] = await reload_test_item(bridge, "read")
            except (AssertionError, OSError, RuntimeError, ValueError) as read_error:
                diagnosis["local_stock_error"] = str(read_error)
            assert native is not None, (f"Native reload projection missing for {operation}. "
                                        f"Refusal {refused['reason'] if refused else 'no refusal event'}. "
                                        f"Local stock {diagnosis.get('local_stock', diagnosis.get('local_stock_error'))}")
            assert (native["operation"], native["guid"], native["rounds"], native["reserve"]) == (
                operation, guid, 8, 8), native
            assert type(native["revision"]) is int and native["revision"] > 0, native
            assert isinstance(native["clip"], str) and native["clip"].startswith("/Game/"), native
            assert diagnosis.get("local_stock") == "8,8,8", diagnosis

            replay = await authenticated(RELOAD_ACTION, f"{guid}@{client.zone_epoch}", operation)
            assert replay["native_guest_weapon"] == receipt, replay
            assert await reload_test_item(bridge, "read") == "8,8,8"
            canonical = (await authenticated("native-guest-weapon-inspect", guid))["native_guest_weapon"]
            assert (canonical["map"], canonical["pawn"], canonical["guid"], canonical["actor_ammo"],
                    canonical["stored_ammo"]) == (area, host_pawn, guid, 8, 8), canonical
            checked = await watch(RELOAD_STEPS[2], **identity, operation=operation)
            assert (checked["id"], checked["operation"], checked["reserve"], checked["no_save_writes"]) == (
                attempt, operation, 8, True), checked
            assert save_fingerprint(title.profile) == local_saves, "The guest stock reload changed a save"
            return {"stock": stock, "canonical": receipt, "guest": native, "host_save_fingerprint_unchanged": True,
                    "guest_save_fingerprint_unchanged": True, "duplicate_replayed_without_debit": True,
                    "independent_host_readback": canonical, "reserve_guid": reserve}
        except Exception as error:
            failure = error
            raise
        finally:
            if worker is not None:
                worker.cancel()
            try:
                await reload_test_item(bridge, "clear")
            except (AssertionError, OSError, RuntimeError, ValueError) as cleanup:
                if failure is None:
                    raise
                failure.add_note(f"Fixture cleanup also failed: {cleanup}")
            finally:
                if worker is not None:
                    try:
                        await worker
                    except asyncio.CancelledError:
                        pass
                    except Exception as worker_error:
                        if failure is None:
                            raise
                        if worker_error is not failure:
                            failure.add_note(f"The ordinary guest worker also failed: {worker_error}")

    async def verify_inventory(client, scope, label, area, pawn):
        bridge = client.bridge
        session, epoch = client.host_session, client.zone_epoch
        identity = {"scope": scope.id, "session": session, "visit": epoch, "map": area, "pawn": pawn}
        if label == "initial":
            prepared = await watch(INVENTORY_STEPS[0], **identity)
            guid, reserve, host_pawn = (prepared[field] for field in ("weapon_guid", "reserve_guid", "host_pawn"))
            assert all(re.fullmatch(r"[0-9A-F]{32}", value) for value in (guid, reserve)) and guid != reserve, prepared
            assert host_pawn.startswith(f"Player_FP_C {area}.") and host_pawn != pawn, prepared
            assert (prepared["scope"], prepared["rounds"], prepared["reserve"]) == (scope.id, 7, 9), prepared
            equipped = (await client.gameplay_action("native-guest-weapon-equip", uuid.uuid4().hex, guid))[
                "native_guest_weapon"]
            assert (equipped["map"], equipped["pawn"], equipped["guid"], equipped["actor_ammo"],
                    equipped["stored_ammo"]) == (area, host_pawn, guid, 7, 7), equipped
            inventory_proof.update(guid=guid, reserve=reserve)
            await watch(INVENTORY_STEPS[1], **identity)

        guid, reserve = (inventory_proof[field] for field in ("guid", "reserve"))
        original = bridge.project_guest_inventory
        applications = []

        async def observe_projection(*fields, **kwargs):
            reply = await original(*fields, **kwargs)
            applications.append((fields, reply))
            return reply

        def selected(frame):
            held = frame.get("native_guest_equipment_selection", {})
            return (held.get("map"), held.get("pawn"), held.get("guid")) == (area, pawn, guid)

        save_before = save_fingerprint(title.profile)
        bridge.project_guest_inventory = observe_projection
        try:
            async with running_client(client) as worker:
                if label == "initial":
                    def bootstrapped():
                        return next((row for row in client.control._event_tail(64)
                                     if row["event"] == INVENTORY_EVENT), None)

                    event = await wait_worker(worker, bootstrapped, "the authoritative inventory receipt")
                    assert len(applications) == 1, applications
                    fields, receipt = applications[0]
                    assert fields[:5] == (session, epoch, area, scope.id, pawn), fields[:5]
                    revision, body = fields[5:]
                    assert type(revision) is int and revision > 0 and type(body) is bytes and body, event
                    rows = bootstrap_stock_rows(body, guid, reserve)
                    assert (receipt["revision"], receipt["state"]) == (revision, "applied"), receipt
                    assert (event["session"], event["epoch"], event["area"], event["pawn"],
                            event["revision"], event["state"]) == (session, epoch, area, pawn, revision, "applied"), event
                    inventory_proof["first_apply"] = fields
                    actor = (await bridge.wait_for(selected, timeout=4))["native_guest_equipment_selection"]
                    replay = await original(*fields)
                    assert (replay["revision"], replay["state"]) == (revision, "already_applied"), replay
                    assert selected(bridge.snapshot()), receipt
                    checked = await watch(INVENTORY_STEPS[2], **identity, body_sha256=sha256(body).hexdigest(), **rows)
                    assert checked["no_save_writes"] is True, checked
                    assert save_fingerprint(title.profile) == save_before, "Initial inventory bootstrap wrote a guest save"
                    return {"receipt": receipt, "stock_equipment": actor, "typed_rows": rows, "body_sha256": sha256(body).hexdigest(),
                            "duplicate": replay, "no_guest_save_writes": True}

                fields = inventory_proof["first_apply"]
                assert fields[:4] == (session, epoch, area, scope.id) and fields[4] != pawn, fields[:5]
                try:
                    await original(*fields)
                except RuntimeError as error:
                    assert str(error) == "guest_inventory_bootstrap_guest_owner", error
                    stale_refusal = str(error)
                else:
                    raise AssertionError("An inventory reply for the retired guest pawn was accepted")
                actor = (await bridge.wait_for(selected, timeout=4))["native_guest_equipment_selection"]
                equipment = await wait_worker(worker, lambda: (
                    observed if (observed := client.gameplay.get("native_equipped_weapon", {})).get("guid") == guid
                    else None), "the retained host weapon")
                stock, event = await stock_reload_event(client, worker, area, pawn)
                canonical, projected = event["native_guest_weapon"], event[RELOAD_PROJECTION]
                assert (canonical["map"], canonical["pawn"], canonical["guid"], canonical["before"], canonical["after"],
                        canonical["reserve_before"], canonical["reserve_after"]) == (
                    area, equipment["pawn"], guid, 7, 8, 9, 8), canonical
                assert (projected["operation"], projected["guid"], projected["rounds"], projected["reserve"]) == (
                    event["operation_id"], guid, 8, 8), projected
                assert isinstance(projected["clip"], str) and projected["clip"].startswith("/Game/"), projected
                assert not applications, "The worker bootstrapped a second time on the retained save"
                checked = await watch(INVENTORY_STEPS[3], **identity, operation=event["operation_id"])
                assert (checked["no_save_writes"], checked["reserve_guid"], checked["reserve"]) == (True, reserve, 8), checked
                assert save_fingerprint(title.profile) == save_before, "Reconnect inventory or reload wrote a guest save"
                return {"stock_equipment": actor, "stock_reload": stock, "canonical_reload": canonical,
                        "guest_reload": projected, "old_pawn_refusal": stale_refusal, "same_save_retained": True,
                        "no_guest_save_writes": True}
        except Exception:
            events = client.control._event_tail(64)
            progress["inventory_diagnostic"] = {"identity": identity, "applications": len(applications),
                "inventory_event": next((entry for entry in reversed(events) if entry["event"] in (
                    INVENTORY_EVENT, "native_guest_inventory_bootstrap_unavailable")), None),
                "equipment": (bridge.snapshot() or {}).get("native_guest_equipment_selection")}
            raise
        finally:
            bridge.project_guest_inventory = original

    async def visit(client, scope, label, *, renew=False):
        progress["step"] = "joining_" + label
        try:
            await client.open_game_link(timeout=20, renew_endpoint=renew)
        except TimeoutError:
            bridge = client.bridge
            progress["received_status"] = (bridge.local_bridge.read_status() or "")[:4096]
            progress["game_packets"] = [client.transport.game_packets_sent, client.transport.game_packets_received]
            progress["commands"] = commands
            raise
        frame = client.last_game
        local = frame.get("pawns", {}).get("local", {}).get("name")
        start = frame.get(native_guest_clock.WORLD_START, {})
        visit_id = client.host_session, client.zone_epoch, client.expected_zone
        assert (frame["state"], frame["map"], frame["server_connection"], frame["save_scope"]) == (
            "connected", OBSERVATORY, True, scope.id), frame
        assert frame["native_resident_guest_status"] is True and isinstance(local, str), frame
        assert local.startswith(f"Player_FP_C {OBSERVATORY}."), frame
        assert client.game_visit == visit_id == (start.get("session"), start.get("epoch"), start.get("map")), start
        assert type(start.get("seed")) is int and type(start.get("milliseconds")) is int and start["milliseconds"] > 0, start
        packets = client.transport.game_packets_sent, client.transport.game_packets_received
        assert min(packets) > 0, packets
        proof = {"scope": scope.id, "sequence": frame["sequence"], "pawn": local,
                 "world_start": start, "packets": list(packets), "relay_port": client.transport.address[1],
                 "stock_port": client.transport.unreal_local_port}
        await watch(label, **proof)
        checks = [
            ("clock", project_clock, (client.bridge, frame, scope, client.zone_epoch, local, label)),
            ("health", project_health, (client, scope, label, OBSERVATORY, local)),
        ]
        if inventory_bootstrap:
            if label in ("initial", "rejoin"):
                checks.append(("inventory", verify_inventory, (client, scope, label, OBSERVATORY, local)))
        elif full_reload and label == "second":
            checks.append(("reload", reload_stock_workflow, (client, frame, scope, local)))
        else:
            checks.append(("reload", project_reload, (client.bridge, frame, label, local)))
        for check, verify, args in checks:
            try:
                proof[check] = await verify(*args)
            except (AssertionError, KeyError, OSError, RuntimeError, ValueError) as error:
                record_check_error(f"{label}_{check}", error)
        return proof

    def isolated(frame, scope):
        assert _isolated_stock_title(frame, saved) and frame["save_scope"] == scope, frame
        assert frame["native_resident_guest_status"] is True, frame
        assert native_guest_clock.KEY not in frame, frame
        assert "native_client_damage" not in frame, frame
        assert "native_guest_equipment_selection" not in frame, frame
        assert "native_guest_reload_intent" not in frame, frame
        return frame["sequence"]

    evidence, commands = {}, []
    for index, (label, released) in enumerate((("initial", "released"), ("second", "second_released"))):
        progress["step"] = "creating_" + label
        name = f"Native guest lifecycle {index + 1}"
        created = await service._character_catalog(profile, name, uuid.uuid4().hex)
        assert created["ok"] and created["character"]["name"] == name, created
        character = created["character"]["character_id"]
        scope = native_host_save.SaveScope(title.profile, uuid.UUID(character).hex)
        invite = service.validate_invite(connection.session(character), build)
        engine = EmbeddedEngine(os.getpid(), mailbox, saved, None, session_directory=guest_directory)
        progress["step"] = "attaching_" + label
        await engine.observe_title()
        before = isolated(engine.bridge.snapshot(), None)
        assert engine.bridge.resident_guest_native_status is True
        engine.attach_local_bridge()
        assert engine.bridge.resident_guest_lifecycle is True and engine.bridge.local_bridge is not None
        command = engine.bridge.command

        async def observe(action, *args, **kwargs):
            result = await command(action, *args, **kwargs)
            if action.startswith(PREFIX) and action != native_guest_clock.APPLY:
                commands.append({"action": action.removeprefix(PREFIX), "scope": result["save_scope"],
                                 "sequence": result["sequence"], "message": result["ack"]["message"]})
            return result

        engine.bridge.command = observe
        transport = None
        try:
            with Control(guest_directory / "run", resident=True) as control:
                await engine.select_save_scope(scope)
                assert isolated(engine.bridge.snapshot(), scope.id) > before
                if index == 0:
                    try:
                        await engine.bridge.command(PREFIX + "release", uuid.uuid4().hex, timeout=5)
                    except RuntimeError as error:
                        assert "scope" in str(error).casefold(), str(error)
                    else:
                        raise AssertionError("The native bridge released a different guest scope")
                    isolated(engine.bridge.snapshot(), scope.id)
                transport = await link.start_client(game_pid=engine.pid)
                client = service.Client(control, transport, invite, engine.bridge,
                                        allowed_maps=frozenset({OBSERVATORY}),
                                        guest_primary_input=inventory_bootstrap or full_reload and label == "second")
                await client.connect(queue=True)
                evidence[label] = await visit(client, scope, label)
                if index == 0:
                    await client.leave_for_rejoin(client.last_game)
                    held = isolated(client.last_game, scope.id)
                    assert held > evidence[label]["sequence"]
                    if health := evidence[label].get("health"):
                        try:
                            await require_health_refusal(engine.bridge, health["identity"], health["applied"], health["maximum"])
                        except (AssertionError, OSError, RuntimeError, ValueError) as error:
                            record_check_error("held_health", error)
                    await watch("held", scope=scope.id, sequence=held)
                    evidence["held"] = {"scope": scope.id, "sequence": held}
                    evidence["rejoin"] = await visit(client, scope, "rejoin", renew=True)
                    assert evidence[label]["world_start"].keys() == evidence["rejoin"]["world_start"].keys()
                    assert all(evidence[label]["world_start"][field] == evidence["rejoin"]["world_start"][field]
                               for field in ("session", "epoch", "map", "seed"))
                progress["step"] = "leaving_" + label
                departure = await client.leave_session()
                assert departure["retirement_confirmed"] is True, departure
                ready = await engine.release()
                sequence = isolated(ready, None)
                assert sequence > evidence["rejoin" if index == 0 else label]["sequence"]
                assert engine.returncode == 0 and engine.bridge.local_bridge is None
                evidence[released] = {"scope": None, "sequence": sequence, "checkpoint": departure["revision"]}
        finally:
            if transport is not None:
                await transport.close()
            if engine.bridge.local_bridge is not None:
                engine.bridge.local_bridge.close()
        await watch(released, **evidence[released])

    expected = ["select", "join", "return", "join", "return", "release", "select", "join", "return", "release"]
    assert [row["action"] for row in commands] == expected, commands
    assert all(row["message"] == "client travel requested" for row in commands if row["action"] == "join"), commands
    assert evidence["initial"]["scope"] != evidence["second"]["scope"]
    assert evidence["released"]["sequence"] < evidence["second"]["sequence"] < evidence["second_released"]["sequence"]
    assert_private_saved_tree(title.profile)
    return {"verified": not check_errors, "pid": title.pid, "ordinary_attachment": True, "commands": commands,
            "worlds": evidence, "wrong_scope_declined": True, "clock_cleared_at_title": True,
            "check_errors": check_errors}


async def run_fixture(title):
    progress = {"step": "startup"}
    receipt = title.bridge.directory / RESULT
    try:
        result = await verify(title, progress)
    except Exception as failure:
        runtime.write_json(receipt, {"verified": False, "pid": title.pid, **progress,
                                     "error_type": type(failure).__name__, "error": str(failure)[:1024]})
        raise
    runtime.write_json(receipt, result)
