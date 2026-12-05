"""Exercise real Direct IP packet loss in the isolated pair's existing guest."""

import asyncio
from contextlib import ExitStack, contextmanager
from hashlib import sha256
import re
import time
import uuid

from tools.silverfish import link, native_gold, native_stock_switch, resident_avatar, runtime


def _replace(stack, owner, name, replacement):
    if name in vars(owner):
        stack.callback(setattr, owner, name, vars(owner)[name])
    else:
        stack.callback(delattr, owner, name)
    setattr(owner, name, replacement)


@contextmanager
def drop_guest_datagrams(client_link, peer):
    """Drop real packets at the exact guest socket, including its retry sockets."""
    initial = client_link._protocol
    assert initial is not None and client_link.connected and client_link.game_access
    assert peer[0] == "127.0.0.1" and initial._transport.get_extra_info("peername") == peer
    counts = {"send": 0, "receive": 0}
    with ExitStack() as restore:
        def block(protocol):
            assert protocol._transport.get_extra_info("peername") == peer

            def send(data, address=None):
                counts["send"] += 1

            def receive(data, address):
                counts["receive"] += 1

            _replace(restore, protocol._transport, "sendto", send)
            _replace(restore, protocol, "datagram_received", receive)

        original = link._ClientProtocol.connection_made

        def connection_made(protocol, transport):
            original(protocol, transport)
            if protocol.client is client_link:
                block(protocol)

        block(initial)
        _replace(restore, link._ClientProtocol, "connection_made", connection_made)
        yield counts


KEY = ("session", "visit", "map", "character")


def _matches(expected, row):
    return all(row.get(key) == expected[key] for key in KEY)


def _path(shared, seat, stage):
    return shared / f"{seat}-stock-transport-recovery-{stage}.json"


def read_recovery_result(shared, guest_pid, host_pid):
    """Verify the recovery witnesses without requiring later stock Quit receipts."""
    if guest_pid == host_pid or any(type(pid) is not int or pid <= 0 for pid in (guest_pid, host_pid)):
        raise ValueError("The recovery proof requires two distinct game processes")
    armed, offline, reserved, guest, host = (
        runtime.read_json(_path(shared, seat, stage), limit=16_384)
        for seat, stage in (("a", "armed"), ("a", "offline"), ("b", "reserved"), ("a", "outcome"), ("b", "outcome"))
    )
    initial_host = runtime.read_json(shared / "b-host-ready.json", limit=16_384)
    initial_guest = runtime.read_json(shared / "a-guest-joined.json", limit=16_384)
    if (any(not _matches(armed, row) for row in (offline, reserved, guest, host))
            or any(row["pid"] != guest_pid for row in (armed, offline, guest, initial_guest))
            or any(row["pid"] != host_pid for row in (reserved, host, initial_host))
            or guest["host_pid"] != host_pid
            or reserved["guest_pid"] != guest_pid or host["guest_pid"] != guest_pid
            or any(row["session"] != armed["session"] for row in (initial_host, initial_guest))
            or initial_guest["character"] != armed["character"]):
        raise ValueError("The recovery witnesses do not name the original pair and visit")
    if (not re.fullmatch(r"[0-9a-f]{32}", armed["session"]) or not re.fullmatch(r"[0-9a-f]{32}", armed["visit"])
            or not armed["map"] or uuid.UUID(armed["character"]).hex != armed["scope"]
            or not armed["pawn"] or armed["pawn"] != offline["pawn"] or armed["pawn"] != guest["previous_pawn"]
            or any(row["scope"] != armed["scope"] for row in (offline, guest, initial_guest))
            or not guest["pawn"] or not host["host_pawn"] or not host["host_guest_pawn"]
            or host["host_guest_pawn"] != guest["host_guest_pawn"] or host["host_pawn"] == host["host_guest_pawn"]
            or any(host[key] != reserved[key] for key in ("scope", "host_pawn", "previous_host_guest_pawn", "revision"))
            or host["scope"] != initial_host["scope"] or host["scope"] == guest["scope"]
            or type(guest["sequence"]) is not int or type(armed["sequence"]) is not int
            or guest["sequence"] <= armed["sequence"]):
        raise ValueError("The recovery witnesses do not qualify the native pawns and save scopes")
    before, after = offline["dropped"], guest["dropped"]
    if (any(row["verified"] is not True or row["save_unchanged"] is not True or row["new_quic_link"] is not True
            for row in (guest, host))
            or guest["same_runtime"] is not True or host["lease_reserved_and_reclaimed"] is not True
            or host["same_unreal_driver"] is not True
            or any(type(before[key]) is not int or type(after[key]) is not int or not 0 <= before[key] <= after[key]
                   for key in ("send", "receive")) or before["send"] <= 0
            or type(host["revision"]) is not int or host["revision"] <= 0
            or not re.fullmatch(r"[0-9a-f]{64}", host["inventory"]["sha256"])):
        raise ValueError("The recovery witnesses do not verify packet loss, re-admission and the unchanged save")
    result = {"verified": True, "guest": guest, "host": host}
    if (change := reserved.get("offline_switch")) is not None:
        if (guest.get("offline_switch") != change or host.get("offline_switch") != change
                or change["after_version"] <= change["before_version"] or not change["media"]):
            raise ValueError("The recovered guest did not display the television state from the outage")
        result["offline_switch"] = change
    return result


def _event(worker, since, name, **fields):
    from ._native_resident_host_detached_save_fixture import worker_events

    return next((row for row in worker_events(worker.control)
                 if row.get("event") == name and row.get("time_unix", 0) >= since
                 and all(row.get(key) == value for key, value in fields.items())), None)


def _settled_stock_equipment(client, frame):
    area, pawn = frame.get("map"), frame.get("pawns", {}).get("local", {}).get("name")
    visit = client.host_session, client.zone_epoch, pawn
    report = frame.get("native_guest_equipment_selection", {})
    sequence, guid = report.get("sequence"), report.get("guid")
    if ((report.get("map"), report.get("pawn")) != (area, pawn)
            or type(sequence) is not int or not 0 < sequence < 2**53 or not native_gold.valid_guid(guid)):
        # The current avatar can already see a held firearm while the stock selection report is pending.
        look = resident_avatar.local_row(frame, guest_scope=(*visit[:2], area, pawn))
        if look and look.split("|")[4] not in {"2", "3"}:
            return {"state": "no-pending-selection"}
        return None
    if client.last_equipment_selection != (visit, sequence):
        return None
    # A terminal refusal also advances last_equipment_selection. Require the successful stock receipt.
    event = _event(client, 0, "native_guest_equipment_selected", sequence=sequence) or {}
    proof = event.get("native_guest_weapon", {})
    if proof.get("ok") is True and (proof.get("map"), proof.get("guid"), proof.get("status")) == (area, guid, "equipped"):
        return {"state": "equipped", "sequence": sequence, "guid": guid}
    return None


async def guest(shared, client, identity, role_frame, *, power_fixture=None):
    from ._native_resident_host_detached_save_fixture import fingerprint, message, wait_for
    from ._native_stock_zone_travel_fixture import await_stock_media, await_stock_power

    transport = client.transport
    engine = client.bridge.process
    current = {**identity, "map": client.expected_zone}
    peer = (client.invite["host"], client.invite["port"])

    def live():
        frame = client.last_game
        if (((client.host_session, client.zone_epoch, frame.get("map"), frame.get("save_scope"),
              frame.get("state"), frame.get("mode"), frame.get("server_connection")) ==
             (current["session"], current["visit"], current["map"], current["scope"],
              "connected", "client", True)) and client.invite["character_id"] == current["character"]
                and not client.stopping and not client.suspended and client.guest_inventory_bootstrap.ready(client)
                and transport.game_access and transport.session_end is None
                and time.monotonic() - client.gameplay_seen < 2):
            return frame
        return None

    def party_player():
        row = client.gameplay.get("players", {}).get(client.viewer_role, {})
        return row if row.get("character_id") == current["character"] else {}

    def ready_to_arm():
        frame = live()
        if (frame and party_player().get("downed") is False
                and (equipment := _settled_stock_equipment(client, frame))):
            return frame, equipment
        return None

    try:
        initial, equipment = await wait_for(
            ready_to_arm, "the current fully joined guest with settled stock equipment", timeout=18,
        )
    except AssertionError:
        frame = client.last_game
        report = frame.get("native_guest_equipment_selection", {})
        pose = resident_avatar.local_row(
            frame, guest_scope=(client.host_session, client.zone_epoch, frame.get("map"),
                                frame.get("pawns", {}).get("local", {}).get("name")),
        )
        runtime.write_json(_path(shared, "a", "setup-timeout"), {
            **current,
            "guest_ready": live() is not None,
            "map": frame.get("map"),
            "pawn": frame.get("pawns", {}).get("local", {}).get("name"),
            "state": frame.get("state"),
            "game_access": transport.game_access,
            "inventory_ready": client.guest_inventory_bootstrap.ready(client),
            "party_downed": party_player().get("downed"),
            "party_health": party_player().get("health"),
            "equipment_report": report,
            "last_equipment_selection": client.last_equipment_selection,
            "pose_kind": pose.split("|")[4] if pose else None,
        })
        raise
    current.update(pawn=initial["pawns"]["local"]["name"],
                   sequence=role_frame(initial, "guest", client.bridge, area=current["map"]), equipment=equipment)
    assert engine.pid == current["pid"] and transport.runtime_id
    runtime_id = transport.runtime_id
    files = fingerprint(engine.profile)
    runtime.write_json(_path(shared, "a", "armed"), current)
    ready = await message(_path(shared, "b", "ready"), lambda row: _matches(current, row)
                          and row.get("guest_pid") == engine.pid)
    television = ready.get("television")
    if power_fixture is not None:
        assert television and await await_stock_power(power_fixture, television, False, client) == b"power\t0\tnone"
    old_link = transport._protocol
    cutoff = time.time()
    started = time.monotonic()
    with drop_guest_datagrams(transport, peer) as dropped:
        await wait_for(lambda: old_link.terminated and not transport.connected,
                       "a real guest QUIC timeout", timeout=24)
        assert dropped["send"] > 0 and old_link.session_end is None
        runtime.write_json(_path(shared, "a", "offline"), {**current, "dropped": dict(dropped)})
        reserved = await message(_path(shared, "b", "reserved"), lambda row: _matches(current, row)
                                 and row.get("pid") == ready["pid"], timeout=20 if power_fixture is not None else 12)
        assert not transport.connected
    released = time.monotonic()

    def resumed():
        frame = live()
        if (frame and transport._protocol is not old_link and client.gameplay_seen > released
                and frame.get("sequence", 0) > current["sequence"]
                and _event(client, cutoff, "client_link_authenticated", character_id=current["character"],
                           resumed=True)):
            if equipment["state"] == "equipped":
                restored = _settled_stock_equipment(client, frame)
                if not restored or restored.get("guid") != equipment["guid"]:
                    return None
            return frame
        return None

    after = await wait_for(resumed, "automatic admission and the original stock equipment on a replacement QUIC link",
                           timeout=38)
    assert transport.runtime_id == runtime_id and fingerprint(engine.profile) == files
    bound = await message(_path(shared, "b", "outcome"), lambda row: _matches(current, row)
                          and row.get("pid") == ready["pid"] and row.get("verified") is True)
    change = None
    if power_fixture is not None:
        change = reserved["offline_switch"]
        assert change["actor"] == television and change["after_version"] > change["before_version"]
        await await_stock_power(power_fixture, television, True, client)
        assert await await_stock_media(power_fixture, television, change["media"]) == change["media"]
        row = client.gameplay.get(native_stock_switch.KEY, {}).get("switches", {}).get(television, {})
        assert row.get(native_stock_switch.OBSERVED, 0) >= change["after_version"] and row.get("powered") is True, row
    latest = {**current, "pawn": after["pawns"]["local"]["name"],
              "sequence": role_frame(after, "guest", client.bridge, area=current["map"])}
    runtime.write_json(_path(shared, "a", "outcome"), {
        **latest, "verified": True, "previous_pawn": current["pawn"], "host_pid": ready["pid"],
        "host_guest_pawn": bound["host_guest_pawn"], "new_quic_link": True, "dropped": dict(dropped),
        "outage_seconds": round(released - started, 3), "same_runtime": True, "save_unchanged": True,
        **({"offline_switch": change} if change is not None else {}),
    })
    return latest


async def _inventory(bridge, identity, pawn):
    body = await bridge.capture_guest_inventory(*(identity[key] for key in KEY), pawn)
    layout, profile, *items = body.splitlines()
    assert layout.startswith(b"inventory-layout\t") and profile.startswith(b"character-profile\t1\t"), body[:200]
    # Keep the existing exact comparison of the profile and stock rows, excluding the selection header.
    summary = {"item_count": len(items), "sha256": sha256(b"\n".join([profile, *sorted(items)])).hexdigest()}
    return summary, body


def _inventory_sections(body):
    header, *rows = body.splitlines()
    names = ("backpack_slots", "equipment_slots", "selected", "carried_rows")
    layout = dict(zip(names, map(int, header.split(b"\t")[1:]), strict=True))
    sections, items, stashes = {}, {}, {}
    for row in rows:
        fields = row.split(b"\t", 5)
        tag = fields[0].decode("ascii")
        sections.setdefault(tag, []).append(row)
        if tag == "item":
            _, store, slot, guid, item_class, text = fields
            identifier = guid.decode("ascii")
            items[identifier] = {"guid": identifier, "store": store.decode("ascii"), "slot": int(slot),
                                 "class_path": item_class.decode("ascii"), "sha256": sha256(text).hexdigest()}
        elif tag == "stash":
            stash = fields[1].decode("ascii")
            stash_slot = 0
        elif tag == "stash-item":
            _, guid, item_class, text = row.split(b"\t", 3)
            stashes[f"{stash}:{stash_slot}"] = {"stash": stash, "slot": stash_slot, "guid": guid.decode("ascii"),
                                              "class_path": item_class.decode("ascii"), "sha256": sha256(text).hexdigest()}
            stash_slot += 1
    sections = {tag: {"rows": len(lines), "sha256": sha256(b"\n".join(sorted(lines))).hexdigest()}
                for tag, lines in sections.items()}
    return {"layout": layout, "sections": sections}, items, stashes


def _changed_inventory_rows(before, after):
    changed = [key for key in sorted(before.keys() | after.keys()) if before.get(key) != after.get(key)]
    return {"count": len(changed), "rows": [{"before": before.get(key), "after": after.get(key)} for key in changed[:24]]}


def _inventory_difference(before, after):
    initial, items_before, stashes_before = _inventory_sections(before)
    latest, items_after, stashes_after = _inventory_sections(after)
    before_sections, after_sections = initial["sections"], latest["sections"]
    return {"before": initial, "after": latest,
            "changed_sections": [tag for tag in sorted(before_sections.keys() | after_sections.keys())
                                 if before_sections.get(tag) != after_sections.get(tag)],
            "changed_items": _changed_inventory_rows(items_before, items_after),
            "changed_stash_items": _changed_inventory_rows(stashes_before, stashes_after)}


def _continuous_inventory_matches(before, after):
    def read(body):
        layout, *rows = body.splitlines()
        durable = sorted(row for row in rows if not row.startswith(b"timed-effects\t"))
        (timed,) = (row for row in rows if row.startswith(b"timed-effects\t"))
        _, version, clock, encoded = timed.split(b"\t", 3)
        assert version == b"2"
        now = int(clock)
        deadlines = {}
        if encoded != b"-":
            for effect in encoded.split(b";"):
                name, remaining = effect.split(b":", 1)
                remaining_ticks = int(remaining)
                assert name and name not in deadlines and remaining_ticks >= 0
                deadlines[name] = now + remaining_ticks
        return layout, durable, now, deadlines

    layout, rows, clock, deadlines = read(before)
    latest_layout, latest_rows, latest_clock, latest_deadlines = read(after)
    remaining = {name: end for name, end in deadlines.items() if end >= latest_clock}
    return (layout == latest_layout and rows == latest_rows and latest_clock >= clock
            and remaining == latest_deadlines)


async def cold_guest(shared, client, pause_exit, identity):
    from ._native_resident_host_detached_save_fixture import fingerprint, message, stock_pause_exit, wait_for
    from ._native_stock_zone_travel_fixture import StockZoneFixture, quick_slot_row

    engine = client.bridge.process
    identity = {**identity, "runtime": client.transport.runtime_id}
    assert identity["runtime"]
    fixture = StockZoneFixture(client, pause_exit, "guest")
    returning = (shared / "b-cold-reserved.json").is_file()
    if not returning:
        runtime.write_json(shared / "a-guest-joined.json", identity)
    await wait_for(lambda: client.guest_inventory_bootstrap.ready(client), "the cold guest's stock inventory")
    if returning:
        prior = await message(shared / "b-cold-reserved.json", lambda row: _matches(identity, row))
        assert prior["guest_pid"] != engine.pid and prior["runtime"] != identity["runtime"], prior
        restored = quick_slot_row(await fixture.action(17, prior["guid"]), prior["guid"], selected=None)
        runtime.write_json(shared / "a-cold-returned.json", {**identity, "stock_slot": restored})
        await message(shared / "b-cold-restored.json", lambda row: _matches(identity, row), timeout=25)
        current = lambda: fingerprint(engine.profile)
        departure, pause = await stock_pause_exit(client, pause_exit, "quit_to_menu", current(), current, role="guest")
        assert departure["retirement_confirmed"]
        runtime.write_json(shared / "a-cold-quit.json", {**identity, "revision": departure["revision"], "pause": pause})
        return

    staged = await message(shared / "b-cold-weapon.json", lambda row: _matches(identity, row), timeout=20)
    guid = staged["guid"]
    quick_slot_row(await fixture.action(15, guid), guid, selected=False)
    assert await fixture.action(16, guid) == b"stock_sidearm_started"
    def settled():
        result = _settled_stock_equipment(client, client.last_game)
        return result if result and result.get("guid") == guid else None

    await wait_for(settled, "the selected cold-test sidearm and host confirmation")
    runtime.write_json(shared / "a-cold-armed.json", {**identity, "guid": guid})
    await asyncio.Future()


async def cold_wipe_guest(shared, client, pause_exit, identity, *, prepared=False, settled=False):
    from tools.silverfish import native_resident_wipe
    from ._native_resident_host_detached_save_fixture import fingerprint, message, stock_pause_exit, wait_for
    from ._native_stock_rest_proof_fixture import prove_guest_stock_rest
    from ._native_stock_party_proof_fixture import _wipe_action, _wipe_guid_set, _wipe_screen, _wipe_state
    from ._native_stock_zone_travel_fixture import StockZoneFixture

    engine = client.bridge.process
    identity = {**identity, "runtime": client.transport.runtime_id}
    fixture = StockZoneFixture(client, pause_exit, "guest")
    returning = (shared / "b-cold-armed.json").is_file()
    hold_prepared = prepared
    hold_resumed = settled and returning
    original_action = client.gameplay_action

    async def hold_prepare_receipt(action, operation, target, **kwargs):
        if hold_prepared and action == native_resident_wipe.PREPARED:
            pending = shared / f"a-cold-wipe-{'replacement' if returning else 'original'}-prepared.json"
            if not pending.is_file():
                frame = client.gameplay[native_resident_wipe.FRAME]
                runtime.write_json(pending, {**identity, "partition": frame["partition"], "wipe": frame["id"]})
            raise RuntimeError("fixture held the prepared wipe receipt")
        if hold_resumed and action == native_resident_wipe.RESUMED:
            pending = shared / "a-cold-wipe-replacement-settled.json"
            if not pending.is_file():
                frame = client.gameplay[native_resident_wipe.FRAME]
                runtime.write_json(pending, {**identity, "wipe": frame["id"]})
            raise RuntimeError("fixture held the settled wipe receipt")
        return await original_action(action, operation, target, **kwargs)

    async def hold_local_recovery(_client, key, _receipt):
        pending = shared / "a-cold-wipe-settlement-seen.json"
        if not pending.is_file():
            runtime.write_json(pending, {**identity, "wipe": key[-1]})
        raise RuntimeError("fixture held the committed wipe before local recovery")

    if prepared or settled:
        client.gameplay_action = hold_prepare_receipt
    if settled and not returning:
        client.resident_wipe._recover = hold_local_recovery
    if not returning:
        runtime.write_json(shared / "a-guest-joined.json", identity)
    await wait_for(lambda: client.guest_inventory_bootstrap.ready(client), "the party-wipe guest's stock inventory")
    if not returning:
        await prove_guest_stock_rest(shared, fixture, identity, client)
        staged = await message(shared / "b-cold-wipe-staged.json", lambda row: _matches(identity, row), timeout=25)
        await _wipe_action(fixture, 104, "|".join(staged["items"]), "stock-party-wipe-guest-seeded", 1)
        assert set(staged["items"]) <= _wipe_guid_set(await _wipe_state(fixture, "local"))
        runtime.write_json(shared / "a-cold-wipe-seeded.json", identity)
        await _wipe_screen(fixture)
        runtime.write_json(shared / "a-cold-wipe-screen.json", identity)
        if prepared or settled:
            item = staged["items"][0]
            assert await _wipe_action(fixture, 107, item, "stock-party-wipe-selected", 2) == [item]
            assert await _wipe_action(fixture, 107, "continue", "stock-party-wipe-continue", 2) == [item]
        await asyncio.Future()

    prior = await message(shared / "b-cold-reserved.json", lambda row: _matches(identity, row), timeout=32)
    assert prior["guest_pid"] != engine.pid and prior["runtime"] != identity["runtime"], prior
    fixture.use_resumed_wipe()
    selected = prior["items"][0] if prepared or settled else "-"
    if settled:
        pending = await message(shared / "a-cold-wipe-replacement-settled.json",
                                lambda row: _matches(identity, row), timeout=30)
        assert pending["wipe"] == prior["wipe"]
        restored = await _wipe_state(fixture, "local")
        assert restored["health"] == restored["maximum"] and not restored["downed_gate"], restored
        assert _wipe_guid_set(restored) == {selected}, restored
        runtime.write_json(shared / "a-cold-returned.json", {**identity, "settled": True})
        hold_resumed = False
    else:
        screen = await _wipe_screen(fixture, selected=selected, enabled=not prepared)
        down = await _wipe_state(fixture, "local")
        assert down["downed_gate"] and set(prior["items"]) <= _wipe_guid_set(down), down
        if prepared:
            pending = await message(shared / "a-cold-wipe-replacement-prepared.json",
                                    lambda row: _matches(identity, row), timeout=15)
            assert pending["wipe"] == prior["wipe"] and pending["partition"] == prior["partition"]
        else:
            selection = await _wipe_action(fixture, 107, "continue", "stock-party-wipe-continue", 2)
            assert selection == ["-"], selection
        runtime.write_json(shared / "a-cold-returned.json", {**identity, "screen": screen, "downed": True})
        hold_prepared = False
    await message(shared / "b-cold-restored.json", lambda row: _matches(identity, row), timeout=30)
    restored = await _wipe_state(fixture, "local")
    assert restored["health"] == restored["maximum"] and not restored["downed_gate"], restored
    expected = {selected} if prepared or settled else _wipe_guid_set(down)
    assert _wipe_guid_set(restored) == expected, restored
    current = lambda: fingerprint(engine.profile)
    departure, pause = await stock_pause_exit(client, pause_exit, "quit_to_menu", current(), current, role="guest")
    assert departure["retirement_confirmed"]
    runtime.write_json(shared / "a-cold-quit.json", {**identity, "revision": departure["revision"], "pause": pause})


async def cold_wipe_host(shared, engine, worker, pause_exit, evidence, character, bound, checkpoint, *, prepared=False, settled=False):
    from ._native_resident_host_detached_save_fixture import fingerprint, message, wait_for
    from ._native_stock_rest_proof_fixture import prove_host_stock_rest
    from ._native_stock_party_proof_fixture import _wipe_action, _wipe_guid_set, _wipe_screen, _wipe_state
    from ._native_stock_zone_travel_fixture import StockZoneFixture, assert_checkpoint_unchanged

    pawn = await wait_for(bound, "the party-wipe guest's initial binding")
    current = {**evidence, "map": worker.last_game["map"], "character": character}
    member, = (entry for entry in worker.members.members if entry.character_id == character)
    relay, driver = worker.relay, member.binding.driver
    lease, role = member.lease_id, member.role
    fixture = StockZoneFixture(worker, pause_exit, "host")
    await prove_host_stock_rest(shared, fixture, current, pawn, checkpoint, engine, worker)
    revision = checkpoint(engine)["revision"]
    files = fingerprint(engine.profile, engine.session_directory)
    host_items, guest_items = ([uuid.uuid4().hex.upper() for _ in range(2)] for _ in range(2))
    extract = prepared or settled
    mode = "extract" if extract else "preserve"
    await _wipe_action(fixture, 104, "|".join((mode, pawn, *host_items, *guest_items)), "stock-party-wipe-staged", 7)
    runtime.write_json(shared / "b-cold-wipe-staged.json", {**current, "items": guest_items})
    await message(shared / "a-cold-wipe-seeded.json", lambda row: _matches(current, row), timeout=20)
    original = _wipe_guid_set(await _wipe_state(fixture, pawn))
    await _wipe_action(fixture, 101, pawn, "stock-party-fatal-fired", 5)
    await wait_for(lambda: worker.party["players"][character]["downed"], "the party-wipe guest is down")
    await _wipe_action(fixture, 105, "local", "stock-party-wipe-host-fatal", 2)
    screen = await _wipe_screen(fixture)
    old = await message(shared / "a-cold-wipe-screen.json", lambda row: _matches(current, row), timeout=24)
    draft = worker.resident_wipe.draft
    assert draft and draft.ready and worker.native_recipients()[character]["pawn"] == pawn
    ready = {**current, "items": guest_items, "guest_pid": old["pid"], "runtime": old["runtime"],
             "old_guest_pawn": pawn, "revision": revision, "wipe": draft.identifier}
    selection = host_items[0] if extract else "-"
    if extract:
        assert await _wipe_action(fixture, 107, selection, "stock-party-wipe-selected", 2) == [selection]
        assert await _wipe_action(fixture, 107, "continue", "stock-party-wipe-continue", 2) == [selection]
    if prepared:
        pending = await message(shared / "a-cold-wipe-original-prepared.json", lambda row: _matches(current, row), timeout=20)
        await wait_for(lambda: "host" in draft.prepared, "the host's staged wipe inventory while the guest receipt is held")
        assert draft.confirmed and draft.planning and not draft.committing and draft.prepared == {"host"}
        original_plan = draft.plans[character]
        assert original_plan.bag and original_plan.digest == pending["partition"] and pending["wipe"] == draft.identifier
        ready["partition"] = original_plan.digest
    elif settled:
        receipt = await message(shared / "a-cold-wipe-settlement-seen.json",
                                lambda row: _matches(current, row), timeout=25)
        assert receipt["wipe"] == draft.identifier
        assert draft.confirmed and draft.committing and draft.prepared == {"host", character}
        assert worker.resident_wipe.recovery and character not in worker.resident_wipe.arrived
    else:
        assert not draft.choices
    runtime.write_json(shared / "b-cold-armed.json", ready)
    await wait_for(lambda: member.disconnected_at is not None, "the crashed guest's reserved lease", timeout=36)
    assert worker.members.get(member.guest_id).lease_id == lease
    if not extract:
        assert await _wipe_action(fixture, 107, "continue", "stock-party-wipe-continue", 2) == ["-"]
        await wait_for(lambda: "host" in draft.choices, "host Continue while the guest is disconnected")
    if settled:
        assert worker.resident_wipe.draft is draft and worker.resident_wipe.recovery
    else:
        waiting = await _wipe_screen(fixture, selected=selection, enabled=False)
        assert waiting["widget"] == screen["widget"] and draft.choices.keys() == ({"host", character} if prepared else {"host"})
    runtime.write_json(shared / "b-cold-reserved.json", ready)

    guest = await message(shared / "a-cold-returned.json", lambda row: _matches(current, row), timeout=80)
    new_pawn = await wait_for(bound, "the party-wipe guest's replacement pawn")
    assert new_pawn != pawn
    if settled:
        assert guest["settled"] and draft.members[character].pawn == pawn
    else:
        assert guest["downed"] and draft.members[character].pawn == new_pawn
    resumed = worker.members.get(member.guest_id)
    assert (resumed.lease_id, resumed.role, resumed.binding.driver) == (lease, role, driver)
    await wait_for(lambda: worker.party["wipe"] is None and worker.resident_wipe.draft is None,
                   "both Continues complete the original party wipe", timeout=25)
    local, remote = await _wipe_state(fixture, "local"), await _wipe_state(fixture, new_pawn)
    assert all(seat["health"] == seat["maximum"] and not seat["downed_gate"] for seat in (local, remote))
    if extract:
        assert _wipe_guid_set(local) == {host_items[0]} and _wipe_guid_set(remote) == {guest_items[0]}
        for owner, item in (("host", host_items[1]), (character, guest_items[1])):
            bag_id = draft.bag_id(owner)
            bag = worker.party["native_backpacks"][bag_id]
            assert bag["owner_id"] == owner and bag["claimed"] is False and item in draft.plans[owner].dropped
            assert set(draft.plans[owner].dropped).isdisjoint(_wipe_guid_set(local) | _wipe_guid_set(remote))
    else:
        assert set(host_items) <= _wipe_guid_set(local) and _wipe_guid_set(remote) == original
    await _wipe_action(fixture, 104, "restore", "stock-party-wipe-rules-restored", 1)
    assert worker.relay is relay and worker.zone_epoch == evidence["visit"]
    assert worker.last_game["pawns"]["local"]["name"] == evidence["pawn"]
    assert_checkpoint_unchanged(engine, checkpoint, revision, files)
    runtime.write_json(shared / "b-cold-restored.json", {
        **ready, "verified": True, "save_unchanged": True, "host_stayed_in_world": True,
        "new_guest_pid": guest["pid"], "new_guest_pawn": new_pawn,
        "host_selected_during_disconnect": not extract, "same_wipe_recovered": True, "recovered_prepared": prepared,
        "recovered_settled": settled,
    })
    await message(shared / "a-cold-quit.json", lambda row: _matches(current, row), timeout=30)


async def cold_travel_wipe_guest(shared, client, pause_exit, identity, *, settled=False, expired=False, loading=False):
    from tools.silverfish import native_resident_wipe as wipe
    from tools.silverfish.travel import CROSSROADS, OBSERVATORY
    from ._native_resident_host_detached_save_fixture import fingerprint, message, stock_pause_exit, wait_for
    from ._native_stock_party_proof_fixture import _wipe_action, _wipe_guid_set, _wipe_screen, _wipe_state
    from ._native_stock_rest_proof_fixture import prove_guest_stock_rest
    from ._native_stock_zone_travel_fixture import StockZoneFixture

    engine = client.bridge.process
    fixture = StockZoneFixture(client, pause_exit, "guest")
    identity = {**identity, "runtime": client.transport.runtime_id, "map": OBSERVATORY}
    returning = (shared / "b-cold-armed.json").is_file()
    original_action = client.gameplay_action
    hold_departure = not settled
    returning_to_destination = expired or loading

    async def hold_departure_receipt(action, operation, target, **kwargs):
        if action == wipe.DEPARTED and (not returning or hold_departure):
            label = "replacement" if returning else "original"
            pending = shared / f"a-cold-wipe-departure-{label}.json"
            if not pending.is_file():
                runtime.write_json(pending, {**identity, "wipe": client.resident_wipe.key[-1]})
            if hold_departure:
                raise RuntimeError("fixture withheld the prepared guest's departure receipt")
        return await original_action(action, operation, target, **kwargs)

    client.gameplay_action = hold_departure_receipt
    if returning:
        prior = await message(shared / "b-cold-reserved.json", lambda row: row["session"] == identity["session"], timeout=38)
        assert prior["guest_pid"] != engine.pid and prior["runtime"] != identity["runtime"]
        fixture.use_resumed_wipe()
        assert client.expected_zone == (OBSERVATORY if returning_to_destination else CROSSROADS)
        assert (client.zone_epoch != prior["visit"]) == returning_to_destination
        actual_visit = client.zone_epoch
        identity = {**identity, "map": CROSSROADS, "visit": prior["visit"]}
        screen = None
        if settled:
            async with asyncio.timeout(15):
                while True:
                    before = await _wipe_state(fixture, "local")
                    expected_posture = before["downed_gate"] != returning_to_destination
                    if expected_posture and _wipe_guid_set(before) == {prior["items"][0]}:
                        break
                    await asyncio.sleep(.1)
            if loading:
                guest_wipe = client.resident_wipe
                await wait_for(lambda: guest_wipe.recovered and guest_wipe.arrived, "the destination wipe receipt")
                session, epoch, destination, _, _, identifier = guest_wipe.key
                assert (session, epoch, destination, identifier) == (identity["session"], actual_visit, OBSERVATORY, prior["wipe"])
                runtime.write_json(shared / "a-cold-wipe-arrival-receipt.json", {
                    **identity, "arrived_visit": epoch, "arrived_map": destination, "wipe": identifier,
                })
            else:
                assert client.gameplay.get(wipe.FRAME) is None
        else:
            screen = await _wipe_screen(fixture, enabled=False)
            before = await _wipe_state(fixture, "local")
            assert before["downed_gate"] and set(prior["items"]) <= _wipe_guid_set(before)
        runtime.write_json(shared / "a-cold-wipe-reopened.json", {
            **identity, "screen": screen, "wipe": prior["wipe"], "joined_visit": actual_visit,
        })
        hold_departure = False
    else:
        runtime.write_json(shared / "a-guest-joined.json", identity)
        await wait_for(lambda: client.guest_inventory_bootstrap.ready(client), "the guest's initial inventory")
        await prove_guest_stock_rest(shared, fixture, identity, client)
        scope = await wait_for(lambda: (scope := client.stock_interaction_scope()) and scope[2] == CROSSROADS and scope,
                               "the guest's stock Crossroads visit", timeout=45)
        identity = {**identity, "visit": scope[1], "map": CROSSROADS, "pawn": scope[3]}
        fixture.reset_wipe_token()
        stage = await message(shared / "b-cold-wipe-staged.json", lambda row: _matches(identity, row), timeout=26)
        await _wipe_action(fixture, 104, "|".join(stage["items"]), "stock-party-wipe-guest-seeded", 1)
        assert set(stage["items"]) <= _wipe_guid_set(await _wipe_state(fixture, "local"))
        runtime.write_json(shared / "a-cold-wipe-seeded.json", identity)
        await _wipe_screen(fixture)
        chosen = stage["items"][0] if settled else "-"
        if settled:
            assert await _wipe_action(fixture, 107, chosen, "stock-party-wipe-selected", 2) == [chosen]
        assert await _wipe_action(fixture, 107, "continue", "stock-party-wipe-continue", 2) == [chosen]
        await asyncio.Future()

    arrived = await message(shared / "b-cold-restored.json", lambda row: (
        row["session"], row["source_visit"], row["map"], row["wipe"]
    ) == (identity["session"], identity["visit"], OBSERVATORY, prior["wipe"]), timeout=55)
    assert client.zone_epoch == arrived["visit"] and client.expected_zone == OBSERVATORY
    fixture.reset_wipe_token()
    after = await _wipe_state(fixture, "local")
    assert after["health"] == after["maximum"] and not after["downed_gate"]
    assert _wipe_guid_set(after) == _wipe_guid_set(before), (before, after)
    if loading:
        from math import dist
        assert dist(after["position"], arrived["placement"]) <= 55, (after, arrived)
    runtime.write_json(shared / "a-cold-returned.json", {**identity, "map": OBSERVATORY, "visit": arrived["visit"]})
    current = lambda: fingerprint(engine.profile)
    departure, pause = await stock_pause_exit(client, pause_exit, "quit_to_menu", current(), current, role="guest")
    assert departure["retirement_confirmed"]
    runtime.write_json(shared / "a-cold-quit.json", {**identity, "revision": departure["revision"], "pause": pause})


async def cold_travel_wipe_host(shared, engine, worker, pause_exit, evidence, character, bound, checkpoint, *, settled=False, expired=False, loading=False):
    from tools.silverfish import native_resident_wipe as wipe
    from tools.silverfish.local_bridge import LocalCommandNotSubmitted
    from tools.silverfish.travel import CROSSROADS, OBSERVATORY
    from ._native_resident_host_detached_save_fixture import character_state, fingerprint, message, wait_for, worker_events
    from ._native_stock_party_proof_fixture import _wipe_action, _wipe_guid_set, _wipe_screen, _wipe_state
    from ._native_stock_rest_proof_fixture import prove_host_stock_rest
    from ._native_stock_zone_travel_fixture import StockZoneFixture, assert_checkpoint_unchanged

    pawn = await wait_for(bound, "the initial guest")
    initial = {**evidence, "map": OBSERVATORY, "character": character}
    fixture = StockZoneFixture(worker, pause_exit, "host")
    await prove_host_stock_rest(shared, fixture, initial, pawn, checkpoint, engine, worker)
    for step in (2, 3):
        assert await fixture.action(step, pawn) == b"stock_approach_positioned", step
    async with asyncio.timeout(5):
        while (crossed := await fixture.action(4, pawn)) == b"zone_fixture_wall_waiting_for_regroup":
            await asyncio.sleep(.075)
    assert crossed == b"stock_overlap_entered", crossed
    await wait_for(lambda: worker.last_game.get("map") == CROSSROADS and worker.zone_epoch != initial["visit"],
                   "the host's stock Crossroads visit", timeout=39)
    pawn = await wait_for(bound, "the guest's bound Crossroads pawn", timeout=30)
    source = {**initial, "map": CROSSROADS, "visit": worker.zone_epoch}
    fixture.reset_wipe_token()
    revision = checkpoint(engine)["revision"]
    files = fingerprint(engine.profile, engine.session_directory)
    host_items, guest_items = ([uuid.uuid4().hex.upper() for _ in range(2)] for _ in range(2))
    mode = "travel-extract" if settled else "travel"
    staged = await _wipe_action(fixture, 104, "|".join((mode, pawn, *host_items, *guest_items)),
                                "stock-party-wipe-travel-staged", 8)
    assert staged[:2] == [CROSSROADS, OBSERVATORY]
    runtime.write_json(shared / "b-cold-wipe-staged.json", {**source, "items": guest_items})
    await message(shared / "a-cold-wipe-seeded.json", lambda row: _matches(source, row), timeout=25)
    original = _wipe_guid_set(await _wipe_state(fixture, pawn))
    await _wipe_action(fixture, 101, pawn, "stock-party-fatal-fired", 5)
    await wait_for(lambda: worker.party["players"][character]["downed"], "the guest's fatal hit")
    await _wipe_action(fixture, 105, "local", "stock-party-wipe-host-fatal", 2)
    await _wipe_screen(fixture)
    arm_file = shared / ("b-cold-wipe-native-travel-started.json" if loading else "b-cold-wipe-native-travel-blocked.json")
    acknowledged = shared / ("b-cold-expired.json" if expired else "a-cold-wipe-reopened.json")
    original_command = engine.bridge.command

    async def hold_travel(command, *args, **kwargs):
        if command != wipe.TRAVEL or acknowledged.is_file():
            return await original_command(command, *args, **kwargs)
        travel = worker.resident_wipe.travel
        evidence = {**source, "source_revision": travel.source_revision, "wipe": worker.resident_wipe.draft.identifier}
        if loading:
            departure = await original_command(command, *args, **kwargs)
            ack = departure.get("ack", {}).get("message")
            assert ack == "stock wipe recovery travel requested", departure
            assert worker.transitioning and travel.anchor is None
            runtime.write_json(arm_file, {**evidence, "departure_ack": ack})
            await message(shared / "b-cold-reserved.json", lambda row: _matches(source, row), timeout=37)
            return departure
        if not arm_file.is_file():
            runtime.write_json(arm_file, evidence)
        raise LocalCommandNotSubmitted("fixture held travel after the source checkpoint")

    if settled:
        engine.bridge.command = hold_travel
        assert await _wipe_action(fixture, 107, host_items[0], "stock-party-wipe-selected", 2) == [host_items[0]]
    chosen = host_items[0] if settled else "-"
    assert await _wipe_action(fixture, 107, "continue", "stock-party-wipe-continue", 2) == [chosen]
    held = await message(shared / "a-cold-wipe-departure-original.json", lambda row: _matches(source, row), timeout=23)
    draft, travel = worker.resident_wipe.draft, worker.resident_wipe.travel
    assert draft.identifier == held["wipe"] and draft.can_commit and draft.committing
    if settled:
        issued = await message(arm_file, lambda row: _matches(source, row), timeout=20)
        assert travel.confirmed == {character} and travel.source_started and set(travel.vitals) == {"host", character}
        source_checkpoint = checkpoint(engine)
        assert travel.source_revision == issued["source_revision"] == source_checkpoint["revision"] == revision + 1
        saved = character_state(source_checkpoint, character)["native_guest_save"]
    else:
        assert not travel.confirmed and not travel.source_started
        assert_checkpoint_unchanged(engine, checkpoint, revision, files)
    member, = (entry for entry in worker.members.members if entry.character_id == character)
    relay, lease = worker.relay, member.lease_id
    armed = {**source, "guest_pid": held["pid"], "runtime": held["runtime"], "wipe": draft.identifier,
             "items": guest_items, "old_guest_pawn": pawn, "revision": revision}
    original_grace = worker.members.grace_seconds
    if expired:
        worker.members.grace_seconds = 2.0
    runtime.write_json(shared / "b-cold-armed.json", armed)
    await wait_for(lambda: member.disconnected_at is not None, "the returning guest's lease", timeout=36)
    worker.members.grace_seconds = original_grace
    assert worker.resident_wipe.draft is draft and worker.zone_epoch == source["visit"]
    if loading:
        assert worker.transitioning and travel.anchor is None
    runtime.write_json(shared / "b-cold-reserved.json", armed)
    if loading:
        await wait_for(lambda: worker.zone_epoch == travel.epoch and not worker.transitioning and travel.anchor,
                       "the host's committed destination listener", timeout=34)
        assert worker.members.get(member.guest_id).lease_id == lease and worker.last_game["remote_clients"] == 0
        assert worker.resident_wipe.draft is draft and character not in worker.resident_wipe.arrived
        runtime.write_json(shared / "b-cold-destination-listener.json", {
            **armed, "arrival_epoch": travel.epoch, "revision": checkpoint(engine)["revision"],
        })
        reopened = await message(shared / "a-cold-wipe-reopened.json", lambda row: _matches(source, row), timeout=55)
    elif expired:
        stock_timeout = worker.last_game.get("connection_timeout", 120)
        await wait_for(lambda: worker.members.get(member.guest_id) is None, "the expired Unreal connection",
                       timeout=max(35, float(stock_timeout) + 10))
        assert character not in worker.roles().values()
        runtime.write_json(acknowledged, armed)
    else:
        reopened = await message(shared / "a-cold-wipe-reopened.json", lambda row: _matches(source, row), timeout=55)
        assert draft.members[character].pawn != pawn
    assert draft.choices[character][1] == ((guest_items[0],) if settled else ())

    await wait_for(lambda: worker.resident_wipe.draft is None and worker.zone_epoch == travel.epoch,
                   "the party fully recovered on the Observatory map", timeout=48)
    assert worker.relay is relay
    assert worker.last_game["map"] == OBSERVATORY and worker.last_game["state"] == "hosting"
    receipt, = [row for row in worker_events(worker.control)
                if row.get("event") == "native_resident_wipe_recovered" and row.get("wipe_id") == draft.identifier]
    assert receipt["travelled"] and receipt["confirmed"] == 2
    fixture.reset_wipe_token()
    local = await _wipe_state(fixture, "local")
    assert local["health"] == local["maximum"] and not local["downed_gate"]
    destination_checkpoint = checkpoint(engine)
    assert destination_checkpoint["revision"] == travel.source_revision + 1 == revision + 2
    assert destination_checkpoint["world"]["map"] == OBSERVATORY
    if expired:
        assert worker.roles() == {"host": "host"} and worker.last_game["remote_clients"] == 0
        assert character_state(destination_checkpoint, character)["native_guest_save"] == saved
        runtime.write_json(shared / "b-cold-travel-complete.json", {
            **armed, "without_guest": True, "revision": destination_checkpoint["revision"],
        })
        reopened = await message(shared / "a-cold-wipe-reopened.json", lambda row: _matches(source, row), timeout=45)
    assert reopened["wipe"] == draft.identifier and reopened["pid"] != armed["guest_pid"]
    assert reopened["joined_visit"] == (travel.epoch if expired or loading else source["visit"])
    if loading:
        acknowledgement = await message(shared / "a-cold-wipe-arrival-receipt.json",
                                        lambda row: _matches(source, row), timeout=8)
        assert (acknowledgement["pid"], acknowledgement["arrived_visit"], acknowledgement["arrived_map"],
                acknowledgement["wipe"]) == (reopened["pid"], travel.epoch, OBSERVATORY, draft.identifier)
    new_pawn = await wait_for(bound, "the guest's Observatory pawn")
    assert (worker.members.get(member.guest_id).lease_id != lease) == expired
    guest = await _wipe_state(fixture, new_pawn)
    assert guest["health"] == guest["maximum"] and not guest["downed_gate"]
    if settled:
        assert _wipe_guid_set(guest) == {guest_items[0]} and _wipe_guid_set(local) == {host_items[0]}
        assert travel.generations[character] == saved
        for owner, dropped in (("host", host_items[1]), (character, guest_items[1])):
            bag = worker.party["native_backpacks"][draft.bag_id(owner)]
            assert bag["owner_id"] == owner and not bag["claimed"] and dropped in draft.plans[owner].dropped
            assert bag == source_checkpoint["world"]["party"]["native_backpacks"][draft.bag_id(owner)]
    else:
        assert _wipe_guid_set(guest) == original and set(host_items) <= _wipe_guid_set(local)
    await _wipe_action(fixture, 104, "restore-travel|" + draft.identifier, "stock-party-wipe-rules-restored", 1)
    runtime.write_json(shared / "b-cold-restored.json", {
        **armed, "map": OBSERVATORY, "visit": travel.epoch, "source_visit": source["visit"],
        "verified": True, "save_unchanged": False, "no_extra_save": True, "host_stayed_in_world": True,
        "new_guest_pid": reopened["pid"], "new_guest_pawn": new_pawn, "same_wipe_recovered": True,
        "recovered_cross_map": True, "departure_confirmed_after_rejoin": not settled,
        "recovered_source_checkpoint": settled, "preserved_bone_piles": settled,
        "expired_guest_restored_after_travel": expired, "interrupted_after_native_departure": loading,
        "placement": list(map(float, travel.placements[character][:3])) if loading else None,
    })
    await message(shared / "a-cold-quit.json", lambda row: _matches(source, row), timeout=28)


async def cold_host(shared, engine, worker, pause_exit, evidence, character, bound, checkpoint):
    from ._native_resident_host_detached_save_fixture import fingerprint, message, wait_for
    from ._native_stock_zone_travel_fixture import (
        StockZoneFixture, assert_checkpoint_unchanged, quick_slot_arguments, quick_slot_row,
    )

    pawn = await wait_for(bound, "the original guest's confirmed stock binding")
    guid = uuid.uuid4().hex.upper()
    current = {**evidence, "map": worker.last_game["map"], "character": character, "guid": guid}
    member, = (entry for entry in worker.members.members if entry.character_id == character)
    relay, driver = worker.relay, member.binding.driver
    old_link = relay._protocols[member.guest_id]
    fixture = StockZoneFixture(worker, pause_exit, "host")
    revision = checkpoint(engine)["revision"]
    files = fingerprint(engine.profile, engine.session_directory)
    original, _ = await _inventory(engine.bridge, current, pawn)
    arguments = quick_slot_arguments(worker, character, pawn, guid)
    quick_slot_row(await fixture.action(15, arguments), guid, selected=False)
    runtime.write_json(shared / "b-cold-weapon.json", current)
    armed = await message(shared / "a-cold-armed.json", lambda row: _matches(current, row), timeout=25)
    assert guid == armed["guid"] and member.runtime_id == armed["runtime"]
    quick_slot_row(await fixture.action(17, arguments), guid)
    expected, body = await _inventory(engine.bridge, current, pawn)
    assert expected != original and guid.encode("ascii") in body
    stamp = time.time()
    ready = {**current, "guest_pid": armed["pid"], "runtime": member.runtime_id, "revision": revision,
             "old_guest_pawn": pawn}
    runtime.write_json(shared / "b-cold-armed.json", ready)
    lost = await wait_for(lambda: old_link.terminated and member.disconnected_at is not None and
                          _event(worker, stamp, "guest_link_lost", guest_id=member.guest_id),
                          "the killed guest's transport loss", timeout=35)
    runtime.write_json(shared / "b-cold-reserved.json", ready)
    returned = await message(shared / "a-cold-returned.json", lambda row: _matches(current, row), timeout=80)
    catalogue = await message(shared / "a-cold-catalogue.json", lambda row: row.get("pid") == returned["pid"])
    assert catalogue["character"] == character
    assert stamp <= catalogue["opened_at"] <= lost["time_unix"], (catalogue, lost)
    assert returned["pid"] != ready["guest_pid"] and returned["runtime"] != ready["runtime"]
    new_pawn = await wait_for(bound, "the restarted guest's confirmed stock binding")
    resumed, = (entry for entry in worker.members.members if entry.character_id == character)
    assert resumed.guest_id == member.guest_id and resumed.runtime_id == returned["runtime"]
    assert worker.relay is relay and relay._protocols[member.guest_id] is not old_link
    assert resumed.binding.driver == driver and resumed.binding.pawn == new_pawn
    assert worker.control.generation == current["session"] and worker.zone_epoch == current["visit"]
    assert worker.last_game["pawns"]["local"]["name"] == evidence["pawn"]
    actual, after = await _inventory(engine.bridge, current, new_pawn)
    assert actual == expected, _inventory_difference(body, after)
    assert returned["stock_slot"]["guid"] == guid
    assert_checkpoint_unchanged(engine, checkpoint, revision, files)
    retired = _event(worker, stamp, "guest_runtime_retired", guest_id=member.guest_id)
    pending = _event(worker, stamp, "guest_runtime_replacement_pending", guest_id=member.guest_id)
    released = _event(worker, stamp, "guest_runtime_old_route_released", guest_id=member.guest_id)
    assert pending and released and retired
    assert pending["old_connection_id"] == released["old_connection_id"] == retired["old_connection_id"]
    assert pending["time_unix"] <= released["time_unix"] <= retired["time_unix"]
    runtime.write_json(shared / "b-cold-restored.json", {
        **ready, "verified": True, "inventory": actual, "save_unchanged": True, "new_guest_pid": returned["pid"],
        "new_runtime": returned["runtime"], "new_guest_pawn": new_pawn, "host_stayed_in_world": True,
        "catalogue_before_loss_seconds": round(lost["time_unix"] - catalogue["opened_at"], 3),
        "retirement_seconds": round(retired["time_unix"] - pending["time_unix"], 3),
    })
    departure = await message(shared / "a-cold-quit.json", lambda row: _matches(current, row), timeout=30)
    assert checkpoint(engine)["revision"] == departure["revision"] > revision


async def host(shared, engine, worker, evidence, character, bound, checkpoint, role_frame, *, power_fixture=None):
    from ._native_resident_host_detached_save_fixture import fingerprint, message, wait_for
    from ._native_stock_zone_travel_fixture import assert_checkpoint_unchanged, await_stock_media, await_stock_power

    initial = worker.last_game
    current = {**evidence, "character": character, "visit": worker.zone_epoch, "map": initial["map"],
               "host_pawn": initial["pawns"]["local"]["name"]}
    armed = await message(_path(shared, "a", "armed"), lambda row: _matches(current, row)
                          and row.get("pid") != engine.pid, timeout=35)
    assert engine.pid == current["pid"] and armed["scope"] == character.replace("-", "")

    def hosting():
        frame = worker.last_game
        if ((worker.control.generation, worker.zone_epoch, frame.get("map"), frame.get("save_scope"),
             frame.get("state"), frame.get("mode"), frame.get("server_connection"),
             frame.get("pawns", {}).get("local", {}).get("name")) ==
                (current["session"], current["visit"], current["map"], current["scope"],
                 "hosting", "host", False, current["host_pawn"]) and not worker.transitioning and not worker.stopping):
            return frame
        return None

    frame = await wait_for(hosting, "the original listening campaign before packet loss")
    role_frame(frame, "host", engine.bridge, area=current["map"])
    pawn = await wait_for(bound, "the exact detached host mirror before packet loss")
    members = [member for member in worker.members.members if member.character_id == character]
    assert len(members) == 1 and members[0].binding.pawn == pawn and frame["remote_clients"] == 1
    member, = members
    assert worker.relay.connected(member.guest_id) and member.runtime_id
    guest_id, lease_id, runtime_id = member.guest_id, member.lease_id, member.runtime_id
    relay = worker.relay
    old_link = relay._protocols[guest_id]
    driver = member.binding.driver
    revision = checkpoint(engine)["revision"]
    files = fingerprint(engine.profile, engine.session_directory)
    inventory, inventory_body = await _inventory(engine.bridge, current, pawn)
    ready = {**current, "guest_pid": armed["pid"], "previous_host_guest_pawn": pawn, "revision": revision}

    def switch_version(powered):
        row = worker.last_game.get(native_stock_switch.KEY, {}).get(television, {})
        return row.get(native_stock_switch.OBSERVED) if row.get("powered") is powered else None

    if power_fixture is not None:
        television = (await power_fixture.action(26)).decode("ascii")
        assert native_stock_switch.actor_package(television) == current["map"], television
        before = await power_fixture.action(28, television)
        assert before in (b"power\t0\tnone", b"power\t1\tnone"), before
        if before == b"power\t1\tnone":
            assert await power_fixture.action(27, television) == b"stock_interact_pressed"
        await await_stock_power(power_fixture, television, False)
        before_version = await wait_for(lambda: switch_version(False), "the unlit television publication")
        ready["television"] = television
    cutoff = time.time()
    runtime.write_json(_path(shared, "b", "ready"), ready)

    def reserve():
        lease = next((row for row in worker.store.status()["leases"] if row["guest_id"] == guest_id), {})
        if (hosting() and worker.relay is relay and old_link.terminated and not relay.connected(guest_id)
                and worker.members.get(guest_id) is member
                and member.disconnected_at is not None and member.lease_id == lease_id
                and (lease.get("character_id"), lease.get("state")) == (character, "reserved")
                and _event(worker, cutoff, "guest_link_lost", guest_id=guest_id)):
            return lease
        return None

    await wait_for(reserve, "the original host to reserve the live guest lease after QUIC loss", timeout=25)
    await message(_path(shared, "a", "offline"), lambda row: _matches(current, row)
                  and row.get("pid") == armed["pid"], timeout=12)
    change = None
    if power_fixture is not None:
        assert reserve()
        assert await power_fixture.action(27, television) == b"stock_interact_pressed"
        await await_stock_power(power_fixture, television, True)
        media = await await_stock_media(power_fixture, television)
        after_version = await wait_for(lambda: switch_version(True), "the powered television publication")
        assert after_version > before_version and reserve()
        change = {"actor": television, "before_version": before_version, "after_version": after_version, "media": media}
    runtime.write_json(_path(shared, "b", "reserved"), {**ready, **({"offline_switch": change} if change else {})})

    def reclaimed():
        frame = hosting()
        target = bound()
        if (frame and frame.get("remote_clients") == 1 and target and worker.relay is relay
                and relay.connected(guest_id) and relay._protocols[guest_id] is not old_link
                and worker.members.get(guest_id) is member and member.disconnected_at is None
                and (member.lease_id, member.runtime_id) == (lease_id, runtime_id)
                and (member.binding.driver, member.binding.pawn) == (driver, target)
                and _event(worker, cutoff, "guest_link_authenticated", guest_id=guest_id,
                           character_id=character, resumed=True)):
            return target
        return None

    recovered = await wait_for(reclaimed, "the same exact native character bound on the original host", timeout=38)
    recovered_inventory, recovered_body = await _inventory(engine.bridge, current, recovered)
    inventory_matches = _continuous_inventory_matches(inventory_body, recovered_body)
    if not inventory_matches:
        runtime.write_json(_path(shared, "b", "inventory-mismatch"), {
            **ready, "verified": False, "host_guest_pawn": recovered, "same_native_pawn": recovered == pawn,
            "lease_reserved_and_reclaimed": True, "same_unreal_driver": True, "new_quic_link": True,
            "inventory_before": inventory, "inventory_after": recovered_inventory,
            **_inventory_difference(inventory_body, recovered_body),
        })
    assert inventory_matches, (inventory, recovered_inventory)
    mirror = assert_checkpoint_unchanged(engine, checkpoint, revision, files)
    runtime.write_json(_path(shared, "b", "outcome"), {
        **ready, "verified": True, "host_guest_pawn": recovered, "lease_reserved_and_reclaimed": True,
        "same_unreal_driver": True, "new_quic_link": True,
        "inventory": inventory, "save_unchanged": True, "prior_checkpoint_mirror": mirror,
        **({"offline_switch": change} if change is not None else {}),
    })
    return recovered
