"""Time co-op work on isolated seats before and after stock travel to Crossroads."""

import asyncio
from pathlib import Path
import math
import re
import struct
import time

from portable_guest_world_start import verify_stock_clock, wait_resident_status
from tools.silverfish import native_downed_markers, native_kill_volume, native_loot, native_package_handoff_journal
from tools.silverfish import native_loose_pickup, native_stash, native_title_entry, runtime
from tools.silverfish.authored_loot import full_name
from tools.silverfish.control import current_status, submit
from tools.silverfish.runtime import MENU
from tools.silverfish.title_handoff import DESCRIPTOR_FILE, TOKEN, _isolated_stock_title
from tools.silverfish.title_session import STATUS_FILE as TITLE_SESSION_STATUS
from tools.silverfish.travel import CROSSROADS


async def compare_acid_reader(seat, probe, *, dynamic):
    action = "acidposereader" if dynamic else "acidphasereader"
    reply = (await probe(seat.bridge, "crossroads-profile", action, reply_end="|end")).removesuffix("|end")
    if reply == "unavailable":
        return None
    assert not reply.startswith("acid reader comparison failed"), reply
    count, native_count, native_ms, lua_ms, native_kib, lua_kib = map(float, reply.split(","))
    return {"pools": int(count), "native_samples": int(native_count), "passes_per_reader": 32,
            "native_ms": native_ms, "lua_ms": lua_ms, "native_heap_growth_kib": native_kib,
            "lua_heap_growth_kib": lua_kib, "all_rows_matched": True}


def instrument_profile(source, *, stock_receipts=False):
    code = (Path(__file__).with_name("fixtures") / "portable_crossroads_profile.lua").read_text(encoding="utf-8")
    startup = ""
    if "SilverfishActivateLocalBridgeDriver" in source:
        startup = """do
    local read = SilverfishReadNativeBridgeLifecycle
    SilverfishProfileBridgeLifecycleStartup = type(read) == "function" and read() or "missing"
end

"""
    action = '    if action == "gcrestore" then\n'
    assert code.count(action) == 1
    code = code.replace(action, """    if action == "bridgelifecycle" and not capture then
        local startup = SilverfishProfileBridgeLifecycleStartup
        local read = SilverfishReadNativeBridgeLifecycle
        local current = type(read) == "function" and read() or "missing"
        message = startup and (startup .. "," .. current) or "unavailable"
    elseif action == "titleunmirror" and not capture then
        local read = SilverfishReadNativeBridgeLifecycle
        if not passive_title_expected then
            message = "unavailable"
        elseif role == "idle" and type(read) == "function" and read() == "ready" and not probe.title_status_window then
            probe.title_status_window = {mirror = status_publication.mirror, status_file_attempts = 0}
            status_publication.mirror = false
            message = "armed"
        else
            message = "passive title observation not available"
        end
    elseif action == "titlemirror" and not capture then
        local window = assert(probe.title_status_window, "no passive title observation window")
        status_publication.mirror = window.mirror
        probe.title_status_window = nil
        message = tostring(window.status_file_attempts)
    elseif action == "pausescope" and not capture then
        local sample = SilverfishProfilePauseScope
        if type(sample) == "function" then
            local ok, result = pcall(function()
                local state = inspect()
                return sample(state, phase(state))
            end)
            message = ok and result or ("pause scope comparison failed: " .. tostring(result))
        else
            message = "unavailable"
        end
    elseif (action == "hostweather" or action == "hostwet") and not capture then
        local sample = SilverfishProfileHostWeather
        if type(sample) == "function" then
            local ok, result = pcall(function()
                local state = inspect()
                return sample(state, phase(state), action == "hostweather")
            end)
            message = ok and result or ("host weather parity failed: " .. tostring(result))
        else
            message = "unavailable"
        end
    elseif action == "titleparity" and not capture then
        local sample = SilverfishProfileNativeTitleRows
        if type(sample) == "function" then
            local ok, result = pcall(function()
                local state = inspect()
                return sample(state, phase(state), status_row)
            end)
            message = ok and result or ("title parity failed: " .. tostring(result))
        else
            message = "unavailable"
        end
    elseif action == "gcrestore" then
""")
    native_fast = "SilverfishMakeFastLocalBridgeCallback(fast_actions, dispatch_fast)" in source
    passive_title = "status_publication.command_attached = active" in source
    native_phase = "SilverfishObserveNativeSessionPhase(" in source
    code = (f"local native_fast_expected = {str(native_fast).lower()}\n"
            f"local passive_title_expected = {str(passive_title).lower()}\n"
            f"local native_phase_expected = {str(native_phase).lower()}\n" + code)
    if native_phase:
        observe = '    if type(SilverfishObserveNativeSessionPhase) == "function" then\n'
        update = "SilverfishUpdateNativeSessionPhase(action, map, port)"
        adopted = ("        role, expected_map, host_listen_port, leaving = "
                   "observed_role, observed_map, observed_port, observed_leaving\n")
        assert all(source.count(marker) == 1 for marker in (observe, update, adopted))
        source = source.replace(observe, observe + "        local prior_role, prior_map, prior_leaving = role, expected_map, leaving\n")
        source = source.replace(update, "status_publication.profile.native_phase_update("
                                "SilverfishUpdateNativeSessionPhase, action, map, port)")
        source = source.replace(adopted, adopted + "        status_publication.profile.native_phase_observe("
                                "state, prior_role, prior_map, prior_leaving, role, observed_phase, leaving)\n")
    if native_fast:
        inspection = ("        pending.dispatched = true\n        SilverfishPublishLocalBridgeReply(pending.ticket,\n"
                      "            native_loot_actions.local_reply(fields, state, current_phase, status_row))")
        assert source.count(inspection) == 1
        source = source.replace(inspection, inspection.replace("        SilverfishPublishLocalBridgeReply",
            '        if fields[2] == "native-loot-inspect" then\n'
            "            status_publication.profile.scheduler_inspection(fields, pending.profile_native_fast, fast_only)\n"
            "        end\n        SilverfishPublishLocalBridgeReply", 1), 1)
    anchor = "local function write_status("
    before, separator, rest = source.partition(anchor)
    if not separator:
        raise ValueError("The status publication anchor changed")
    names = r"(?:(?:native_[a-z_]+|players(?:\.critters)?)\.[\w]+|guest_save\.sync)"
    wrapper = "status_publication.profile.call"
    rest, protected = re.subn(r"\bpcall\((" + names + r"|tick)(?=[,)])",
                              lambda m: 'pcall(' + wrapper + ', "' + m[1] + '", ' + m[1], rest)
    rest, direct = re.subn(
        r"(?<!function )\b(" + names + r"|inspect|write_status|read_command|observe_session|current_world)\((?=[^)]*\))",
                           lambda m: wrapper + '("' + m[1] + '", ' + m[1]
                           + ("" if rest[m.end()] == ")" else ", "), rest)
    if protected < 10 or direct < 20:
        raise ValueError("The gameplay timing anchors changed")
    status_code, boundary, after_status = rest.partition("\nlocal function observe_session()")
    assert boundary
    mark = "status_publication.profile.status_mark"
    native_reply = "published = SilverfishPublishLocalBridgeReplyRows(pending.ticket, rows, periodic_due)"
    lua_join_guard = "(join_in_native or reply_in_native)" if native_reply in status_code else "join_in_native"
    census_publish = ("            published, frame = SilverfishPublishLocalBridgeStatusRows(rows, census_token, "
                      "census_local_health,\n                status_publication.mirror)\n")
    census_rows = census_publish in status_code
    watch = "    if status_publication.profile.session_watch then status_publication.profile.session_watch(state) end\n"
    if native_phase:
        session_fields = ('    if current_phase == "hosting" or current_phase == "connected" then\n'
                          '        rows[#rows + 1] = status_row("native-guest-ui-memory", 1)')
        assert status_code.count(session_fields) == 1
        row_witness = "    status_publication.profile.native_phase_row(state, current_phase, rows[4])\n"
        status_code = status_code.replace(session_fields, row_witness + watch + session_fields)
    for needle, call in (
        ("    sequence = sequence + 1\n", f"    {mark}()\n" + ("" if native_phase else watch)),
        ("    if not failure then\n", f'    {mark}("status_base_rows")\n'),
        ("        local crate_rows\n", f'        {mark}("status_gameplay_rows")\n'),
        ('    rows[#rows + 1] = ""\n', f'    {mark}("status_world_rows")\n'),
        (f'    local frame = not {lua_join_guard} and table.concat(rows, "\\n") or nil\n', None),
        ("    if resident_title and status_publication.installed and status_publication.memory_live",
         f'    {mark}("status_native_publish")\n'),
    ):
        assert status_code.count(needle) == 1, needle
        if call is None:
            sample_args = "rows, census_token, census_local_health" if census_rows else "rows"
            status_code = status_code.replace(needle, needle + f'    {mark}("status_concat", #rows - 1, frame and #frame or nil)\n'
                                              f'    status_publication.profile.keep_status_sample({sample_args})\n')
        else:
            status_code = status_code.replace(needle, call + needle)
    status_file_write = '    local temporary = destination .. ".tmp"\n'
    assert status_code.count(status_file_write) == 1
    status_code = status_code.replace(status_file_write, """    local window = status_publication.profile.title_status_window
    if window and destination == status_path then window.status_file_attempts = window.status_file_attempts + 1 end
""" + status_file_write)
    status_code = status_code.replace(native_reply, 'published = ' + wrapper
                                      + '("status_native_reply", SilverfishPublishLocalBridgeReplyRows, '
                                        'pending.ticket, rows, periodic_due)')
    if census_rows:
        assert status_code.count(census_publish) == 1
        status_code = status_code.replace(
            census_publish, f'            published, frame = {wrapper}("status_native_session_publish",\n'
            '                SilverfishPublishLocalBridgeStatusRows, rows, census_token, census_local_health,\n'
            '                status_publication.mirror)\n'
            '            status_publication.profile.session_published(published, frame, rows, state, current_phase,\n'
            '                census_local_health)\n'
            + ('            if published then status_publication.profile.stock_receipt("native-status-publication", 0)'
               ' end\n' if stock_receipts else ''),
        )
    rest = status_code + boundary + after_status
    if stock_receipts:
        native_publish = "        status_publication.memory_live = SilverfishPublishLocalBridgeStatusRows(rows)\n"
        if native_publish in rest:
            rest = rest.replace(native_publish, native_publish
                                + '        if status_publication.memory_live then\n'
                                '            status_publication.profile.stock_receipt("native-status-publication", 0)\n'
                                '        end\n', 1)
        fast_dispatch = ("        status_publication.dispatch(os.clock(), fields, pending, false, true)\n" if native_fast
                         else "            status_publication.dispatch(os.clock(), fields, pending, false)\n")
        if fast_dispatch in rest:
            indent = fast_dispatch[:len(fast_dispatch) - len(fast_dispatch.lstrip())]
            rest = rest.replace(fast_dispatch, indent + 'status_publication.profile.stock_receipt("fast/" .. fields[2], 0)\n'
                                + fast_dispatch, 1)
        # Keep the private status mirror available to the runner while exercising the
        # installed compact interaction branch. Scope validation still runs normally.
        scope = "if resident_title and status_publication.installed and status_publication.memory_live and not status_publication.mirror then"
        gate = ("if interaction and pending and not periodic and current_phase == interaction.phase\n"
                "        and status_publication.compact() and status_publication.steady(state, current_phase) then")
        admission = gate.replace("status_publication.compact()", "resident_title and status_publication.installed "
                                                                  "and status_publication.memory_live")
        publish = "        SilverfishPublishLocalBridgeReply(pending.ticket, readback and reply .. readback or reply)"
        assert all(rest.count(marker) == 1 for marker in (gate, publish))
        rest = rest.replace(scope, scope.replace(" and not status_publication.mirror", ""))
        rest = rest.replace(gate, admission)
        rest = rest.replace(publish, "        if accepted then status_publication.profile.stock_receipt("
                            "fields[2], #reply + (readback and #readback or 0)) end\n" + publish)
        health_call = (f'{wrapper}("native_guest_ui.health_reply", native_guest_ui.health_reply, '
                       'fields, state, current_phase, sequence, status_row)')
        health_publish = f"        SilverfishPublishLocalBridgeReply(pending.ticket,\n            {health_call})"
        if health_publish in rest:
            health_gate = ('if fields and pending and fields[2] == "native-guest-health-project" and current_phase == "connected"\n'
                           '        and status_publication.compact() and status_publication.steady(state, current_phase) then')
            assert rest.count(health_gate) == 1
            rest = rest.replace(health_gate, health_gate.replace(
                "status_publication.compact()", "resident_title and status_publication.installed "
                "and status_publication.memory_live"))
            rest = rest.replace(health_publish,
                f"        local reply = {health_call}\n"
                '        if reply:find("\\taccepted\\tstock co-op guest health projected\\t", 1, true) then\n'
                "            status_publication.profile.stock_receipt(fields[2], #reply)\n"
                "        end\n        SilverfishPublishLocalBridgeReply(pending.ticket, reply)")
        host_control = ('and not periodic and current_phase == "hosting" and status_publication.compact()\n'
                        '        and status_publication.steady(state, current_phase) and os.clock() < status_publication.next_frame')
        if 'status_row("native-host-control-reply"' in rest:
            assert rest.count(host_control) == 1
            rest = rest.replace(host_control, host_control.replace(
                "status_publication.compact()", "resident_title and status_publication.installed "
                "and status_publication.memory_live"))
            host_receipt = 'sequence, receipt or "-", accepted and "accepted" or "error", message)\n'
            assert rest.count(host_receipt) == 1
            rest = rest.replace(host_receipt, host_receipt
                                + '        if accepted then status_publication.profile.stock_receipt(fields[2], #reply + 1) end\n')
    tick = ("local function tick(fields, pending, periodic, fast_only)\n" if native_fast
            else "local function tick(fields, pending, periodic)\n")
    assert rest.count(tick) == 1
    if native_fast:
        pending = "            pending = {ticket = ticket, fields = fields, dispatched = false}\n"
        assert rest.count(pending) == 1
        rest = rest.replace(pending, pending + "            pending.profile_native_fast = true\n")
    rest = rest.replace(tick, tick + "    local profile_fields = fields\n"
                        "    status_publication.profile.command(profile_fields, periodic, false)\n")
    final_write = '    status_publication.profile.call("write_status", write_status, state, current_phase, not projected'
    assert rest.count(final_write) == 1
    rest = rest.replace(final_write, '    status_publication.profile.command(profile_fields, periodic, true)\n' + final_write)
    first_observer = "    pcall(" + wrapper + ', "native_zone_loading.refresh", native_zone_loading.refresh, current_world)\n'
    cache = "local observer_world = status_publication.get_observer_world"
    observer_world = "observer_world" if cache in rest else "current_world"
    last_observer = ('    if not leaving then pcall(' + wrapper + ', "native_player_avatar.animate_use", '
                     f'native_player_avatar.animate_use, {observer_world}) end\n')
    assert rest.count(first_observer) == rest.count(last_observer) == 1
    observer_start = rest.index(first_observer)
    observer_end = rest.index(last_observer) + len(last_observer)
    observers = "".join("    " + line for line in rest[observer_start:observer_end].splitlines(keepends=True))
    rest = (rest[:observer_start]
            + '    local observers_suspended, status_suspended = status_publication.profile.host_maintenance_suspended()\n'
            '    if not observers_suspended then\n'
            '        local profile_at, profile_cycles = status_publication.profile.observers_begin()\n'
            + observers + '        status_publication.profile.observers_end(profile_at, profile_cycles)\n'
            '    end\n' + rest[observer_end:])
    periodic = "    local periodic = now >= status_publication.next_snapshot or now >= status_publication.next_frame\n"
    assert rest.count(periodic) == 1
    rest = rest.replace(periodic, "    local periodic = not status_suspended and (now >= status_publication.next_snapshot"
                        " or now >= status_publication.next_frame)\n")
    if cache in rest:
        lookup = 'status_publication.observer_world = ' + wrapper + '("current_world", current_world)'
        assert rest.count(cache) == rest.count(lookup) == 1
        rest = rest.replace(lookup, "status_publication.observer_world = status_publication.profile.read_observer_world()")
        rest = rest.replace(cache, "local observer_world = status_publication.profile.observer_resolver("
                            "status_publication.get_observer_world)")
    mailbox = 'io.open(command_path, "rb")'
    assert before.count(mailbox) == 1
    before = before.replace(mailbox, f'{wrapper}("command_mailbox", io.open, command_path, "rb")')
    viewport = 'FindFirstOf("GameViewportClient")'
    assert before.count(viewport) == 1
    before = before.replace(viewport, f'{wrapper}("viewport_discovery", FindFirstOf, "GameViewportClient")')
    player_query = "statics:GetAllActorsOfClass(world, class, out)"
    assert before.count(player_query) == 1
    before = before.replace(player_query, f'{wrapper}("player_actor_query", function() {player_query} end)')
    fallback_query = 'FindAllOf("Player_FP_C")'
    assert before.count(fallback_query) == 1
    before = before.replace(fallback_query, f'{wrapper}("player_actor_fallback", FindAllOf, "Player_FP_C")')
    return startup + before + "status_publication.profile = (function()\n" + code + "\nend)()\n\n" + anchor + rest


async def read_stock_receipts(seat, probe):
    raw = await probe(seat.bridge, "crossroads-profile", "stockreceipts", reply_end="|end")
    return {name: {"count": int(count), "maximum_bytes": int(size)}
            for name, count, size in (row.split(",") for row in raw.removesuffix("|end").split(";") if row)}


async def read_collector_modes(host, guest, probe):
    replies = await asyncio.gather(*(probe(seat.bridge, "crossroads-profile", "gcstate", reply_end="|end")
                                     for seat in (host, guest)))
    modes = {}
    for role, reply in zip(("host", "guest"), replies, strict=True):
        original, active = reply.removesuffix("|end").split(",")
        modes[role] = {"original": original, "active": active}
    return modes


async def session_profile_request(seat, probe, action):
    reply = await probe(seat.bridge, "crossroads-profile", action, reply_end="|end")
    return reply.removesuffix("|end")


async def read_native_bridge_lifecycle(host, guest, probe, *, expected):
    async def sample(seat):
        deadline = time.monotonic() + 8
        while True:
            reply = await session_profile_request(seat, probe, "bridgelifecycle")
            if reply == "unavailable":
                return None
            startup, current = reply.split(",")
            assert startup == "initialized", (seat.bridge.process.pid, reply)
            if current == expected:
                return {"pid": seat.bridge.process.pid, "before_lua_adapter": startup, "current": current}
            assert current in {"initialized", "ready", "attached"}, reply
            assert time.monotonic() < deadline, (seat.bridge.process.pid, expected, current)
            await asyncio.sleep(0.2)

    samples = await asyncio.gather(*(sample(seat) for seat in (host, guest)))
    if all(sample is None for sample in samples):
        return {}
    assert all(samples), samples
    return dict(zip(("host", "guest"), samples, strict=True))


async def read_session_title(seat, probe, *, watched=False):
    reply = await session_profile_request(seat, probe, "sessiontitleresult" if watched else "sessiontitle")
    if reply == "unavailable":
        return None
    area, *phase = reply.split(",")
    assert area == MENU, reply
    result = {"map": area, "native_roles_refused": ["host", "client"]}
    if phase:
        owner, derived, sequence = phase
        assert (owner, derived) == ("idle", "ready") and int(sequence) > 0, reply
        result["native_ownership_phase"] = {"mode": owner, "phase": derived, "row_sequence": int(sequence),
                                            "stock_reducer_and_literal_row_matched": True}
    return result


async def read_session_census(host, guest, probe, area):
    seats = {"host": host, "guest": guest}
    async def sample(seat):
        try:
            async with asyncio.timeout(4):
                while (reply := await session_profile_request(seat, probe, "sessioncensus")) == "awaiting-publication":
                    await asyncio.sleep(.15)
                return reply
        except TimeoutError as error:
            raise AssertionError(f"No qualified native session frame was published in {area}") from error

    replies = await asyncio.gather(*(sample(seat) for seat in seats.values()))
    evidence = {}
    for seat, reply in zip(seats, replies, strict=True):
        if reply == "unavailable":
            continue
        assert not reply.startswith("session census comparison failed"), (seat, reply)
        (map_name, pawns, count, bytes_, override_bytes, traveled, frame_bytes, frame_sequence,
         native_ms, lua_ms, native_kib, lua_kib, *phase) = reply.split(",")
        assert map_name == area and int(pawns) >= 2 and int(count) == 64, (seat, reply)
        assert min(int(bytes_), int(override_bytes), int(frame_bytes), int(frame_sequence)) > 0, (seat, reply)
        assert traveled in ("0", "1"), reply
        evidence[seat] = {"map": map_name, "pawns": int(pawns), "passes_per_path": int(count),
                          "native_ms": float(native_ms), "legacy_ms": float(lua_ms),
                          "native_heap_growth_kib": float(native_kib), "legacy_heap_growth_kib": float(lua_kib),
                          "status_bytes": int(bytes_), "status_bytes_with_local_health_override": int(override_bytes),
                          "session_and_pawn_rows_matched": True, "inspection_matched": True,
                          "published_frame_bytes": int(frame_bytes), "published_frame_sequence": int(frame_sequence),
                          "native_memory_publication_matched_legacy_bytes": True,
                          "geometry_skipped_health_and_save": True, "invalid_role_and_world_refused": True,
                          "invalidated_status_token_refused": True, "prior_travel_map_refused": traveled == "1"}
        if phase:
            owner, derived, derived_sequence = phase
            assert (owner, derived) == (("host", "hosting") if seat == "host" else ("client", "connected")), reply
            assert int(derived_sequence) > 0, reply
            evidence[seat]["native_ownership_phase"] = {
                "mode": owner, "phase": derived, "row_sequence": int(derived_sequence),
                "stock_reducer_and_session_row_matched": True,
            }
    assert not evidence or set(evidence) == set(seats), evidence
    return evidence


async def verify_native_clock_dispatch(guest, run, area, epoch, pawn, probe):
    async def sample():
        reply = await session_profile_request(guest, probe, "clockdispatch")
        if reply == "unavailable":
            return None
        assert not reply.startswith("clock dispatch profile failed"), reply
        accepted, refused, fallbacks, lua_ids, *receipt = reply.split("\t")
        counts = {"native_accepted": int(accepted), "native_refused": int(refused), "lua_apply_calls": int(fallbacks)}
        assert min(counts.values()) >= 0 and bool(counts["native_accepted"]) == bool(receipt), reply
        result = {"counts": counts, "lua_ids": set(filter(None, lua_ids.split(",")))}
        if receipt:
            nonce, map_name, name, visit, sequence, status_sequence, entered_lua = receipt
            assert re.fullmatch(r"[0-9a-f]{32}", nonce) and int(sequence) > 0 and int(status_sequence) > 0, reply
            assert entered_lua in ("0", "1"), reply
            result["receipt"] = {"command_id": nonce, "map": map_name, "pawn": name, "epoch": visit,
                                 "sequence": int(sequence), "status_sequence": int(status_sequence),
                                 "entered_lua": entered_lua == "1"}
        return result

    first = await sample()
    if first is None:
        return None
    renewals = {}

    def record(report):
        receipt = report.get("receipt")
        if not receipt or (receipt["map"], receipt["epoch"], receipt["pawn"]) != (area, epoch, pawn):
            return
        assert not receipt["entered_lua"], receipt
        sequence = receipt["sequence"]
        if previous := renewals.get(sequence):
            assert previous == receipt, (previous, receipt)
        else:
            assert not renewals or sequence > max(renewals), (renewals, receipt)
            renewals[sequence] = receipt

    latest = first
    record(first)
    try:
        async with asyncio.timeout(10):
            while len(renewals) < 2:
                await asyncio.sleep(.12)
                latest = await sample()
                assert latest is not None
                record(latest)
            while True:
                widget = await verify_stock_clock(run, area, epoch, pawn)
                latest = await sample()
                assert latest is not None
                record(latest)
                if matched := renewals.get(widget["sequence"]):
                    accepted_ids = {receipt["command_id"] for receipt in renewals.values()}
                    assert len(accepted_ids) == len(renewals) and accepted_ids.isdisjoint(latest["lua_ids"]), renewals
                    return {"native_renewals": list(renewals.values()), "widget": widget,
                            "widget_command_id": matched["command_id"], "first_counters": first["counts"],
                            "last_counters": latest["counts"]}
                await asyncio.sleep(.12)
    except TimeoutError as error:
        raise AssertionError(f"No stock widget matched two native clock renewals in {area} visit {epoch}; "
                             f"observed {list(renewals)}, counters {latest['counts']}") from error


async def read_native_health_dispatch(guest, probe):
    reply = await session_profile_request(guest, probe, "healthdispatch")
    if reply == "unavailable":
        return None
    assert not reply.startswith("health dispatch profile failed"), reply
    lua, separator, history = reply.partition("\n")
    assert separator
    receipts = []
    for line in history.splitlines():
        fields = line.split("\t")
        assert (len(fields) in (13, 15, 16, 18, 19, 20) and fields[:2] == ["native-guest-health-reply", "1"]
                and fields[9:11] == ["accepted", "stock co-op guest health projected"]), line
        nonce, status_sequence, area, session, epoch, character, pawn = fields[2:9]
        assert re.fullmatch(r"[0-9a-f]{32}", nonce) and int(status_sequence) > 0, line
        health, maximum = map(float, fields[11:13])
        regen = float(fields[14]) if len(fields) >= 15 and fields[14] != "-" else None
        assert 0 <= health <= maximum <= 1_000_000 and maximum >= 1 and (regen is None or 0 <= regen <= maximum), line
        receipts.append({"command_id": nonce, "map": area, "host_session": session, "epoch": epoch,
                         "character": character, "pawn": pawn, "status_sequence": int(status_sequence),
                         "health": health, "maximum": maximum, "regen": regen,
                         "reply_bytes": len(line.encode("utf-8")) + 1})
    return {"receipts": receipts, "lua_ids": set(filter(None, lua.split(",")))}


async def wait_native_health_dispatch(guest, probe, scope, excluded, stage, predicate):
    last = None
    try:
        async with asyncio.timeout(6):
            while True:
                last = await read_native_health_dispatch(guest, probe)
                assert last is not None, "Native health dispatch witness disappeared"
                for receipt in last["receipts"]:
                    if (tuple(receipt[key] for key in ("map", "host_session", "epoch", "character", "pawn")) == scope
                            and receipt["command_id"] not in excluded and predicate(receipt)):
                        assert receipt["command_id"] not in last["lua_ids"] and 0 < receipt["reply_bytes"] <= 1024, receipt
                        return receipt
                await asyncio.sleep(.12)
    except TimeoutError as error:
        raise AssertionError(f"No exact native guest health receipt for {stage} in {scope[0]}: {last}") from error


async def verify_native_health_scope(guest, probe):
    try:
        async with asyncio.timeout(4):
            while (reply := await session_profile_request(guest, probe, "healthdispatchprobe")) == "awaiting-scope":
                await asyncio.sleep(.15)
    except TimeoutError as error:
        raise AssertionError("The active guest could not qualify native health preflight") from error
    assert reply in {"9", "11", "12", "14", "15", "16"}, reply
    return {"validated_fields": int(reply), "wrong_character_refused": True, "wrong_host_session_refused": True,
            "wrong_visit_refused": True, "stock_health_unchanged": True}


def instrument_guest_health_dispatch(source):
    anchor = "local function project_health(fields, state, phase, reply)\n"
    if source.count(anchor) != 1:
        raise ValueError("The stock guest health fallback anchor changed")
    return source.replace(anchor, anchor + "    SilverfishProfileCrossroadsHealthLuaProjection(fields[1])\n", 1)


def instrument_guest_clock_dispatch(source):
    anchor = 'function clock.command(fields, state, phase)\n    local action = fields[2]\n'
    if source.count(anchor) != 1:
        raise ValueError("The stock guest clock fallback anchor changed")
    return source.replace(anchor, anchor + """
    if action == "native-guest-clock-apply" then
        SilverfishProfileCrossroadsClockLuaFallback(fields[1])
    end
""", 1)


def instrument_kill_volume(source, *, measure=False, recovery_fixture=False):
    if measure:
        anchor = "local geometry = stock_box(state)"
        assert source.count(anchor) == 1
        source = source.replace(anchor, 'local geometry = SilverfishProfileCrossroadsCall("kill_volume_geometry", stock_box, state)')
    if recovery_fixture:
        gate = 'and os.getenv("SILVERFISH_COOP_NATIVE_FIXTURES") == "1"'
        assert source.count(gate) == 1
        source = source.replace(gate, 'and (os.getenv("SILVERFISH_COOP_NATIVE_FIXTURES") == "1"'
                                ' or os.getenv("SILVERFISH_COOP_TITLE_FIXTURES") == "1")')
    return source


async def verify_crossroads_recovery(host, guest, _pawn):
    from live_downed_input_smoke import input_proof

    host_run, guest_run = host.campaign / "run", guest.client / "run"

    async def local_input(run, *, downed):
        def observed(frame):
            game = frame["game"]
            pawn = game.get("pawns", {}).get("local", {}).get("name")
            inventory = "clear" if run == host_run else "not_applicable"
            return pawn and input_proof(game, pawn, downed=downed, inventory=inventory)

        frame = await wait_resident_status(run, observed)
        return frame["game"]["player_local_input"]

    receipts = {}
    for role, slot, helper_slot, helper_run in (
        ("guest", "guest", "local", host_run), ("host", "local", "guest", guest_run),
    ):
        before = await wait_resident_status(host_run, lambda frame:
            frame.get("link_connected")
            and frame["game"].get(native_kill_volume.KEY, {}).get("state") == "armed"
            and frame["game"].get("player_effects", {}).get(slot, {}).get("state") == "standing")
        game = before["game"]
        victim, helper = game["pawns"][slot], game["pawns"][helper_slot]
        victim_name = victim["name"]
        prior = game.get(native_kill_volume.RECOVERED, {}).get(victim_name, {}).get("sequence", 0)
        drop = await host.bridge.command(native_kill_volume.FIXTURE, victim_name, timeout=5)
        assert native_kill_volume.pending(drop), drop.get(native_kill_volume.KEY)
        fallen = await wait_resident_status(host_run, lambda frame:
            frame["game"].get(native_kill_volume.RECOVERED, {}).get(victim_name, {}).get("sequence", 0) > prior
            and frame["game"].get("player_effects", {}).get(slot, {}).get("state") == "downed")
        receipt = fallen["game"][native_kill_volume.RECOVERED][victim_name]
        status = fallen["game"][native_kill_volume.KEY]
        assert receipt["placement"] == "teammate" and receipt["native_health_at_down"] == 0, receipt
        assert math.dist(receipt["location"], helper["location"]) <= 250, receipt
        assert status["overlaps_vetoed"] > game[native_kill_volume.KEY]["overlaps_vetoed"] and not status["fault"], status
        assert fallen["link_connected"] and (fallen["generation"], fallen["zone_epoch"]) == (
            before["generation"], before["zone_epoch"])

        def guest_observed(frame):
            if frame.get("zone_epoch") != before["zone_epoch"]:
                return False
            effects = frame["game"].get("player_effects", {})
            if role == "guest":
                return effects.get("local", {}).get("state") == "downed"
            host_down = frame.get("gameplay", {}).get("players", {}).get("host", {}).get("downed")
            return host_down and effects.get("guest", {}).get("crouched") is True

        await wait_resident_status(guest_run, guest_observed)
        victim_run = guest_run if role == "guest" else host_run
        downed_input = await local_input(victim_run, downed=True)
        if role == "host":
            await wait_resident_status(guest_run, lambda frame:
                "host" in frame["game"].get(native_downed_markers.KEY, {}).get("markers", {}))
        revived = await submit(helper_run, "native-interaction-fixture")
        assert revived["ok"] and revived["native_interaction_fixture"], revived
        after = await wait_resident_status(host_run, lambda frame:
            frame["game"].get("player_effects", {}).get(slot, {}).get("state") == "standing"
            and frame["game"]["pawns"][slot]["name"] == victim_name
            and frame["game"]["pawns"][slot]["health"] > 0)
        assert after["game"]["pawns"][helper_slot]["health"] >= helper["health"], after["game"]["pawns"]
        receipts[role] = {"recovered": receipt, "revived_health": after["game"]["pawns"][slot]["health"],
                          "downed_input": downed_input, "revived_input": await local_input(victim_run, downed=False)}
        if role == "host":
            await wait_resident_status(guest_run, lambda frame:
                frame.get("gameplay", {}).get("players", {}).get("host", {}).get("downed") is False
                and "host" not in frame["game"].get(native_downed_markers.KEY, {}).get("markers", {}))
            receipts[role]["guest_marker_appeared_and_cleared"] = True
    return {"stock_crossroads_recovery": receipts}


def instrument_title_rows(source):
    if "SilverfishNativeTitleRows" not in source:
        return source
    start = "\nfunction title.rows(state, phase, status_row, idle_sequence)\n"
    branch = "        if report then return {report, startup} end\n"
    stop = "\nreturn title\n"
    assert all(source.count(anchor) == 1 for anchor in (start, branch, stop))
    source = source.replace(start, "\nlocal profiled_native_title\n" + start)
    source = source.replace(branch, """        if report then
            profiled_native_title = {report = report, startup = startup, sequence = idle_sequence}
            return {report, startup}
        end
""")
    return source.replace(stop, r"""

function SilverfishProfileNativeTitleRows(state, phase, row)
    local native = assert(SilverfishNativeTitleRows, "missing native title row producer")
    local sample = profiled_native_title
    if not on_title(state, phase) or not sample or not sample.sequence then return "pending" end
    local expected = lua_rows(state, phase, row, sample.sequence)
    local function read(current_phase, world)
        return native(world, state.controller, current_phase, not not state.listening, state.server,
            state.clients, state.local_pawn ~= nil, sample.sequence)
    end
    local report, startup = read(phase, state.world)
    assert(report == expected[1] and startup == expected[2],
        "native and stock title rows differ")
    if sample.report ~= report or sample.startup ~= startup then return "pending" end
    local opening, opening_startup = read("opening", state.world)
    local stock_opening = lua_rows(state, "opening", row, sample.sequence)
    assert(opening == stock_opening[1] and opening_startup == nil and stock_opening[2] == nil,
        "native opening title differs from stock or advertises startup readiness")
    assert(read("hosting", state.world) == nil and read(phase, nil) == nil,
        "native title producer accepted another phase or an absent world")
    return table.concat({tostring(sample.sequence), report, startup}, "\n")
end

return title
""")


async def read_native_title_parity(seat, probe, *, expected="ready", command_frame=None):
    deadline = time.monotonic() + 8
    while True:
        reply = await session_profile_request(seat, probe, "titleparity")
        if reply == "unavailable":
            return None
        if reply != "pending":
            if command_frame is None or reply.startswith("title parity failed"):
                break
            if int(reply.partition("\n")[0]) > command_frame["sequence"]:
                break
        assert time.monotonic() < deadline, "No newer native title rows matched stock for the current menu"
        await asyncio.sleep(.15)
    assert not reply.startswith("title parity failed"), reply
    sequence, emitted, *startup = reply.splitlines()
    sequence = int(sequence)
    report = native_title_entry.parse(emitted.split("\t"), "ready", MENU)
    assert report["state"] == expected, report
    if command_frame is None:
        published = await seat.bridge.wait_for(lambda game: game["sequence"] >= sequence
                                               and game.get(native_title_entry.KEY) == report, timeout=5)
    else:
        published = command_frame
        assert published.get(native_title_entry.KEY) == report, published
    if expected == "ready":
        receipt, = startup
        captured_startup = native_title_entry.parse_startup(receipt.split("\t"), {
            "mode": "idle", "state": "ready", "map": MENU, "sequence": sequence, native_title_entry.KEY: report,
        })
        assert _isolated_stock_title(published, seat.profile / "Saved"), published
        assert published[native_title_entry.STARTUP_KEY]["saved_directory"] == captured_startup["saved_directory"]
    else:
        assert not startup and native_title_entry.STARTUP_KEY not in published, published
        assert report["reason"] == "stock_menu_below_dialog" and not report["top"], report
    return {"sequence": sequence, "published_sequence": published["sequence"], "title": report,
            "exact_stock_rows": True, "opening_not_ready": True, "wrong_world_and_phase_refused": True,
            "worker_startup_ready": expected == "ready"}


async def verify_title_stack_readiness(seat, probe, original, *, offer_changed=None):
    fixture = "native-title-settings-widget-fixture"
    mounted = await seat.bridge.command(fixture, "mount")
    assert mounted["ack"]["message"] == "title_settings_fixture_mounted", mounted
    covered = None
    try:
        covered = await seat.bridge.command(fixture, "cover")
        assert covered["ack"]["message"] == "title_settings_fixture_stale_read_write_blocked_removed", covered
        if offer_changed:
            await offer_changed("waiting_title")
        shadowed = await read_native_title_parity(seat, probe, expected="waiting",
                                                  command_frame=covered if offer_changed else None)
        assert shadowed and shadowed["title"] == covered[native_title_entry.KEY]
        title, baseline = shadowed["title"], original["title"]
        assert title["menu_stack"] == baseline["menu_stack"] + 1, shadowed
        assert title["widget"] == baseline["widget"] and title["controller"] == baseline["controller"], shadowed
    finally:
        current = seat.bridge.snapshot() or {}
        menu_covered = current.get(native_title_entry.KEY, {}).get("reason") == "stock_menu_below_dialog"
        operation = "uncover" if covered is not None or menu_covered else "remove"
        uncovered = await seat.bridge.command(fixture, operation)
    if offer_changed:
        await offer_changed("offered")
    returned = await read_native_title_parity(seat, probe, command_frame=uncovered if offer_changed else None)
    assert returned and returned["title"] == original["title"] and returned["sequence"] > shadowed["sequence"], returned
    return {"covered": shadowed, "returned": returned}


async def verify_passive_title_status(seat, probe, original):
    directory = seat.bridge.directory
    status_path = directory / "status.tsv"
    descriptor = directory / DESCRIPTOR_FILE
    generations = []

    async def offer_changed(expected):
        async with asyncio.timeout(5):
            while True:
                try:
                    status = runtime.read_json(directory / TITLE_SESSION_STATUS)
                    fields = descriptor.read_text(encoding="ascii").split("\t", 3) if descriptor.exists() else ()
                except (FileNotFoundError, PermissionError):
                    pass
                else:
                    if status.get("state") == expected:
                        if expected == "waiting_title":
                            if not fields:
                                return
                        elif len(fields) == 4 and TOKEN.fullmatch(fields[1]) and fields[1] not in generations:
                            generations.append(fields[1])
                            return
                await asyncio.sleep(.1)

    await offer_changed("offered")
    armed = await session_profile_request(seat, probe, "titleunmirror")
    if armed == "unavailable":
        return None
    assert armed == "armed", armed
    try:
        previous_file = (status_path.stat().st_mtime_ns, status_path.read_bytes()) if status_path.exists() else None
        proof = await verify_title_stack_readiness(seat, probe, original, offer_changed=offer_changed)
        current_file = (status_path.stat().st_mtime_ns, status_path.read_bytes()) if status_path.exists() else None
        assert current_file == previous_file, "A periodic status file changed during passive observation"
        assert not (directory / "status.tsv.tmp").exists()
    finally:
        attempted = await session_profile_request(seat, probe, "titlemirror")
    assert attempted == "0", attempted
    assert len(generations) == 2, generations
    assert proof["returned"]["sequence"] > proof["covered"]["sequence"] > original["sequence"]
    return {**proof, "pid": seat.bridge.process.pid, "withdrawn_and_new_offer": True,
            "status_file_attempts": int(attempted), "status_file_present_before_window": previous_file is not None}


def instrument_zone_walls(source):
    anchor = "local sources = wall_sources(world, scope.map, route, scope.fixture, scope.secondary)"
    assert source.count(anchor) == 1
    source = source.replace(anchor, 'local sources = SilverfishProfileCrossroadsCall("zone_wall_sources", '
                            'wall_sources, world, scope.map, route, scope.fixture, scope.secondary)')
    batch_prefix = "        certified, discovered = SilverfishSnapshotNativeWallOverlapSources(world_address, refresh_discovered"
    reuse_call = batch_prefix + ", authored_overlap_storage)\n"
    has_reuse = reuse_call in source
    batch_call = reuse_call if has_reuse else batch_prefix + ")\n"
    has_batch = batch_call in source
    if has_batch:
        source = source.replace("local function wall_sources(", "local profiled_wall_batch\nlocal function wall_sources(", 1)
        source = source.replace(batch_call, batch_call + """        if type(certified) == "table" then
            if not profiled_wall_batch or profiled_wall_batch.world ~= world_address then
                profiled_wall_batch = {world = world_address}
            end
            local prior = profiled_wall_batch
            local key = prior.key or next(certified)
            local wrapper = key and certified[key]
            if wrapper and rawequal(prior.authored, certified) and rawequal(prior.wrapper, wrapper) then
                prior.reused = true
            end
            prior.key, prior.wrapper, prior.authored = key, wrapper, certified
            if refresh_discovered then prior.discovery = type(discovered) == "table" end
        end
""", 1)
    end = "\nreturn wall\n"
    assert source.count(end) == 1
    fixture = ("" if has_batch else "local profiled_wall_batch\n")
    fixture += f"local profiled_wall_reuse = {'true' if has_reuse else 'false'}\n"
    fixture += """
function SilverfishProfileCrossroadsWallSources(world, map)
    local certify = SilverfishCertifyNativeAuthoredOverlapWall
    if type(certify) ~= "function" then return "unavailable" end
    local plans = assert(authored_routes[map], "missing authored Crossroads wall plans")
    local address = world:GetAddress()
    scan_authored(world, plans, nil, os.time())
    local qualified = {}
    for _, plan in ipairs(plans) do
        if plan.kind == "overlap" then
            local actor = qualified_source(scanned_actors[plan.actor], world, plan)
            if actor then
                local actor_address = actor:GetAddress()
                assert(certify(address, actor_address, plan.actor, plan.entrance) == true,
                    "native wall rejected a current authored overlap: " .. plan.actor)
                assert(same(qualified_source(actor, world, plan, address), actor),
                    "native zone source differed from stock")
                assert(certify(address + 1, actor_address, plan.actor, plan.entrance) == nil
                    and certify(address, actor_address + 1, plan.actor, plan.entrance) == nil
                    and certify(address, actor_address, plan.actor, plan.entrance .. "_missing") == nil,
                    "native wall accepted another scope or entrance")
                qualified[#qualified + 1] = {actor, plan}
            end
        end
    end
    assert(#qualified > 0, "no stock authored overlaps observed for comparison")
    local count = 64
    local function read(world_address)
        for _, sample in ipairs(qualified) do
            qualified_source(sample[1], world, sample[2], world_address)
        end
    end
    local sample = SilverfishSnapshotNativeWallOverlapSources
    local native = function() read(address) end
    local batch_fields = ""
    if type(sample) == "function" then
        local authored, discovered = sample(address, true)
        local observed = profiled_wall_batch
        assert(type(authored) == "table" and observed and observed.world == address,
            "stock wall sync did not use the native batch in the active world")
        assert(sample(address + 1, false) == nil and sample(0, true) == nil,
            "native wall batch accepted a stale world")
        for _, item in ipairs(qualified) do
            local fixture, plan = item[1], item[2]
            assert(same(authored[plan.actor], fixture) and same(observed.authored[plan.actor], fixture),
                "native batch authored fixture differs from stock: " .. plan.actor)
        end
        local authored_count = 0
        for _ in pairs(authored) do authored_count = authored_count + 1 end
        assert(authored_count == #qualified, "native batch authored count differs from stock")
        local discovery_count = -1
        if type(discovered) == "table" then
            local route = assert(zones[map])
            local known = {}
            for _, plan in ipairs(plans) do known[plan.actor] = true end
            if route.fixture then known[route.fixture] = true end
            if route.secondary then known[route.secondary.fixture] = true end
            local prior_world, prior_sources, prior_after = discovered_world, discovered_sources, discover_after
            local ok, expected, actual = pcall(function()
                discovered_world, discovered_sources, discover_after = nil, {}, 0
                local legacy = discovered_walls(world, known, nil, os.time())
                discovered_world, discovered_sources, discover_after = nil, {}, 0
                local batch = discovered_walls(world, known, discovered, os.time())
                return legacy, batch
            end)
            discovered_world, discovered_sources, discover_after = prior_world, prior_sources, prior_after
            assert(ok, expected)
            discovery_count = 0
            for path, row in pairs(expected) do
                local item = actual[path]
                assert(item and same(item.fixture, row.fixture) and item.tag == row.tag
                    and item.kind == row.kind and item.discovered == row.discovered,
                    "native batch discovered fixture differs from stock: " .. path)
                discovery_count = discovery_count + 1
            end
            for path in pairs(actual) do assert(expected[path], "native batch added an unexpected fixture: " .. path) end
        end
        batch_fields = (",%d,%d,%d"):format(authored_count, discovery_count, observed.discovery and 1 or 0)
        native = function() return sample(address, false) end
        if profiled_wall_reuse then
            assert(observed.reused, "ordinary wall sync did not retain its authored table and wrapper")
            local storage, wrappers = {}, {}
            assert(rawequal(sample(address, false, storage), storage), "native wall batch replaced supplied storage")
            for _, item in ipairs(qualified) do wrappers[item[2].actor] = storage[item[2].actor] end
            assert(rawequal(sample(address, false, storage), storage), "native wall did not reuse warm storage")
            for name, wrapper in pairs(wrappers) do
                assert(rawequal(storage[name], wrapper), "native wall replaced the unchanged wrapper: " .. name)
            end
            local actor, name = qualified[1][1], qualified[1][2].actor
            assert(sample(address + 1, false, storage) == nil and rawequal(storage[name], wrappers[name]),
                "stale world changed retained authored wrappers")
            storage[name] = false
            assert(rawequal(sample(address, false, storage), storage) and same(storage[name], actor),
                "native wall did not replace an unqualified authored wrapper")
            local function warm() return sample(address, false, storage) end
            local reuse_count = 32
            local warm_ms, fresh_ms, warm_kib, fresh_kib = SilverfishProfileCrossroadsCompare(reuse_count, warm, native)
            batch_fields = batch_fields .. (",%d,%.3f,%.3f,%.3f,%.3f"):format(
                reuse_count, warm_ms, fresh_ms, warm_kib, fresh_kib)
            native = warm
        end
    end
    local native_ms, lua_ms, native_kib, lua_kib = SilverfishProfileCrossroadsCompare(count, native, read)
    return ("%d%s,%d,%.3f,%.3f,%.3f,%.3f"):format(
        #qualified, batch_fields, count, native_ms, lua_ms, native_kib, lua_kib)
end

function SilverfishProfileCrossroadsExitPosition()
    local read, scope, stamp = SilverfishReadNativeExitApproachPosition, approach_scope, SilverfishBridgeProfileStamp
    if type(read) ~= "function" or not scope then return "unavailable" end
    local world, address = scope.world_address, scope.pawn_address
    local x, y, z = read(world, address)
    local expected = scope.pawn:K2_GetActorLocation()
    assert(finite(x) and finite(y) and finite(z) and math.abs(x - expected.X) <= .001
        and math.abs(y - expected.Y) <= .001 and math.abs(z - expected.Z) <= .001,
        "native exit position differs from the stock location")
    assert(read(0, address) == nil and read(world, 0) == nil, "native exit position accepted a different scope")
    local running = collectgarbage("isrunning")
    collectgarbage("stop")
    local ok, result = pcall(function()
        local count = 64
        local function measure(call, ...)
            local heap, start = collectgarbage("count"), stamp()
            for _ = 1, count do call(...) end
            return (stamp() - start) / 1000, collectgarbage("count") - heap
        end
        local function stock()
            local point = scope.pawn:K2_GetActorLocation()
            return point.X, point.Y, point.Z
        end
        local n1, nk1 = measure(read, world, address)
        local s1, sk1 = measure(stock)
        local s2, sk2 = measure(stock)
        local n2, nk2 = measure(read, world, address)
        return ("%d,%.3f,%.3f,%.3f,%.3f"):format(count * 2, n1 + n2, s1 + s2, nk1 + nk2, sk1 + sk2)
    end)
    if running then collectgarbage("restart") end
    if not ok then error(result, 0) end
    return result
end
"""
    return source.replace(end, fixture + end)


def instrument_stash_binding(source):
    anchor = "local function report(state, phase)"
    insertion = "local function identifier(id)"
    assert source.count(anchor) == source.count(insertion) == 1
    return source.replace(anchor, "local function qualify_binding(state, phase)").replace(
        insertion, 'local function report(...)\n'
        '    return SilverfishProfileCrossroadsCall("stash_ui_binding", qualify_binding, ...)\n'
        'end\n\n' + insertion)


def instrument_host_stash_status(source):
    native_start = "    local instance, pawn, save, combined\n    if observing and type(SilverfishReadNativeHostStashStatus)"
    if native_start not in source:
        return source
    native_end = "    if not instance then instance, pawn, save, combined = stock_owner(state, phase) end\n"
    assert source.count(native_start) == source.count(native_end) == 1
    setup = source[source.index(native_start):source.index(native_end)]
    end = "\nreturn stash\n"
    assert source.count(end) == 1
    return source.replace(end, """
function SilverfishProfileCrossroadsHostStash(state, phase)
    assert(phase == "hosting", "host stash benchmark requires the listen seat")
    local native = SilverfishReadNativeHostStashStatus
    assert(type(native) == "function", "missing native host stash status reader")
    local function previous() return stock_owner(state, phase) end
    local function current()
        local observing = true
""" + setup + """        return instance, pawn, save, combined
    end
    local old_instance, old_pawn, old_save, old_combined = previous()
    local instance, pawn, save, combined = current()
    assert(same(instance, old_instance) and same(pawn, old_pawn) and same(save, old_save)
        and type(combined) == "boolean" and combined == old_combined, "native host stash owner differs from stock")
    local world, address, controller = state.world:GetAddress(), pawn:GetAddress(), state.controller:GetAddress()
    assert(native(state.map .. "_missing", world, address, controller) == nil
        and native(state.map, world, address, controller + 1) == nil, "native stash accepted another map or controller")
    local rows, owner = stash.rows(state, phase, table.pack)
    local setting = rows[1]
    assert(setting and setting[1] == "native-stash-setting" and setting[2] == state.map
        and setting[3] == (combined and 1 or 0) and owner and same(owner.save, save)
        and same(owner.instance, instance), "normal stash status lost its setting or canonical owner")
    local count = 64
    local native_ms, prior_ms, native_kib, prior_kib = SilverfishProfileCrossroadsCompare(count, current, previous)
    return ("%d,%d,%.3f,%.3f,%.3f,%.3f"):format(combined and 1 or 0, count,
        native_ms, prior_ms, native_kib, prior_kib)
end

return stash
""", 1)


def instrument_avatar_lean(source):
    anchor = "function lean_bridge.update(get_world, role, leaving)"
    read = "SilverfishReadNativeLocalLean(current.pawn_address, current.world_address, role == \"host\")"
    assert source.count(anchor) == source.count(read) == 1
    fixture = """
local lean_sample_count = 0
local function check_native_lean(current, world, host)
    local roll = SilverfishProfileCrossroadsCall("avatar_lean.native_read", SilverfishReadNativeLocalLean,
        current.pawn_address, current.world_address, host)
    if type(roll) == "number" and math.abs(roll) > 4 then
        local legacy = avatar.local_lean(current.pawn, world)
        assert(legacy and math.abs(roll - legacy) < 0.001, "Native lean disagreed with the stock component")
        lean_sample_count = lean_sample_count + 1
    end
    return roll
end

SilverfishProfileLocalLean = function()
    local current = assert(scope, "Local stock lean scope unavailable")
    local pawn, world, host = current.pawn_address, current.world_address, current.role == "host"
    local native = SilverfishReadNativeLocalLean
    local function legacy()
        if qualify_lua(current, current.world) then return avatar.local_lean(current.pawn, current.world) end
    end
    local value, expected = native(pawn, world, host), legacy()
    assert(type(value) == "number" and type(expected) == "number" and math.abs(value - expected) < 0.001)
    assert(native(pawn + 1, world, host) == nil and native(pawn, world + 1, host) == nil
        and native(pawn, world, not host) == nil, "Lean read accepted a different pawn, world or role")
    local reads = 256
    local function measure(read, ...)
        local start = SilverfishBridgeProfileStamp()
        for _ = 1, reads do read(...) end
        return (SilverfishBridgeProfileStamp() - start) / 1000
    end
    local native_ms, legacy_ms = measure(native, pawn, world, host), measure(legacy)
    return ("%d,%.3f,%.3f,%d"):format(reads, native_ms, legacy_ms, lean_sample_count)
end

"""
    return source.replace(read, 'check_native_lean(current, world, role == "host")').replace(anchor, fixture + anchor)


async def compare_lean_reader(seat, probe):
    info = await probe(seat.bridge, "crossroads-profile", "lean", reply_end="|end")
    reads, native_ms, legacy_ms, held = info.removesuffix("|end").split(",")
    return {"reads_per_path": int(reads), "native_ms": float(native_ms), "lua_ms": float(legacy_ms),
            "nonzero_samples_matched": int(held), "wrong_pawn_world_and_role_refused": True}


def instrument_input_mappings(source):
    original = "local function observe_mapping("
    anchor = "local function verified_mapping("
    insertion = "local function host_inventory_state("
    if any(source.count(value) != 1 for value in (original, anchor, insertion)):
        raise ValueError("The input mapping timing anchors changed")
    wrapper = (
        "local function observe_mapping(...)\n"
        '    return SilverfishProfileCrossroadsCall("players.observe_mapping", collect_mapping, ...)\n'
        "end\n\n"
    )
    probe = r'''
function SilverfishProfileStandingMapping(state)
    local native = SilverfishReadNativeStandingActionMappings
    if type(native) ~= "function" then return "unavailable" end
    local pawn = state.local_pawn and state.local_pawn.pawn
    assert(valid(pawn) and pawn:IsLocallyControlled() and pawn.Dead == false, "expected the standing local pawn")
    local controller = pawn.Controller
    local player_input = valid(controller) and controller.PlayerInput or nil
    local original = StaticFindObject(gameplay_input_path)
    assert(valid(player_input) and valid(original), "standing Enhanced Input is unavailable")
    local stock = player_input.AppliedInputContexts:Contains(original)
    local mappings = player_input.EnhancedActionMappings
    local count = #mappings
    local address, owner, world = pawn:GetAddress(), controller:GetAddress(), state.world:GetAddress()
    local function native_view()
        return observe_standing_mapping(controller, pawn, count, stock)
    end
    local function lua_view()
        return collect_mapping(mappings, count, stock, false)
    end

    local measured_count, mask = native(address, owner)
    local expected, actual = lua_view(), native_view()
    assert(stock and measured_count == count and count > 0 and math.type(mask) == "integer"
        and mask >= 0 and mask < (1 << #input_fields), "native standing scope or row count differs")
    assert(verified_mapping(expected, nil, false) and verified_mapping(actual, nil, false),
        "standing stock controls did not qualify")
    for index, label in ipairs(input_fields) do
        assert(actual.flags[label] == expected.flags[label]
            and actual.flags[label] == (mask & (1 << (index - 1)) ~= 0), "standing input flag differs: " .. label)
    end
    assert(native(0, owner) == nil and native(address, 0) == nil
        and native(world, owner) == nil and native(address, world) == nil, "accepted an invalid standing identity")

    local function measure(reader)
        local started, heap = SilverfishBridgeProfileStamp(), collectgarbage("count")
        for _ = 1, 32 do reader() end
        return (SilverfishBridgeProfileStamp() - started) / 1000, collectgarbage("count") - heap
    end
    local running = collectgarbage("isrunning")
    collectgarbage("stop")
    local ok, result = pcall(function()
        local native_first, native_first_kib = measure(native_view)
        local lua_first, lua_first_kib = measure(lua_view)
        local lua_second, lua_second_kib = measure(lua_view)
        local native_second, native_second_kib = measure(native_view)
        return ("%d,%d,%d,%.3f,%.3f,%.3f,%.3f"):format(count, mask, 64, native_first + native_second,
            lua_first + lua_second, native_first_kib + native_second_kib, lua_first_kib + lua_second_kib)
    end)
    if running then collectgarbage("restart") end
    if not ok then error(result, 0) end
    return result
end

'''
    source = source.replace(original, "local function collect_mapping(").replace(anchor, wrapper + anchor)
    return source.replace(insertion, probe + insertion, 1)


def instrument_inline_crate_scan(source):
    probes = {
        "sample(state, phase, status_row, profiles)": (
            "local readings = ", "crate_inline_scan", "sample, state, phase, status_row, profiles"),
        "refresh_blocks(scan)": ("            ", "crate_snapshot_refresh", "refresh_blocks, scan"),
        "refresh_blocks(sampler)": ("if sampled then ", "crate_command_refresh", "refresh_blocks, sampler"),
    }
    for call, (prefix, name, arguments) in probes.items():
        anchor = prefix + call
        if source.count(anchor) != 1:
            raise ValueError(f"The crate status timing anchor changed: {name}")
        source = source.replace(anchor, f'{prefix}SilverfishProfileCrossroadsCall("{name}", {arguments})')
    return source


def _crate_timing_overlay(source, replacements):
    for anchor, replacement in replacements:
        if source.count(anchor) != 1:
            raise ValueError(f"The crate timing anchor changed: {anchor.strip()}")
        source = source.replace(anchor, replacement, 1)
    return source


def instrument_crate_input_timing(source):
    prepare = """            local reply = require("native_loot_actions").prepare_outcome(state, phase, profile.name, sequence, status_row)
            if reply and SilverfishEnqueueLocalBridgeInput(press .. reply) then return end
"""
    receipts = "    local receipts = table.pack(SilverfishReadNativeLootCrateReceipts(detail.pawn:GetAddress()))\n"
    visit = "        if profile then accept(index, profile, detail.name, sequence, pried, guest) end\n"
    fallback = "        SilverfishEnqueueLocalBridgeInput(press)\n"
    return _crate_timing_overlay(source, (
        (receipts, """    local timing = SilverfishPortableCrateTiming
    local stamp = timing and timing.map == state.map and SilverfishBridgeProfileStamp
    local read_start = stamp and stamp()
""" + receipts + "    local read_end = stamp and stamp()\n"),
        (visit, """        if stamp and profile and profile.name == timing.crate and sequence > timing.last_receipt then
            timing.last_receipt = sequence
            timing.push("receipt", state.map, profile.name, sequence, read_start, read_end)
        end
""" + visit),
        (prepare, """            local timing = SilverfishPortableCrateTiming
            local stamp = timing and timing.map == state.map and timing.crate == profile.name and SilverfishBridgeProfileStamp
            local prepare_start = stamp and stamp()
            local reply = require("native_loot_actions").prepare_outcome(state, phase, profile.name, sequence, status_row)
            local prepare_return = stamp and stamp()
            local enqueue_start = reply and stamp and stamp()
            local enqueued = reply and SilverfishEnqueueLocalBridgeInput(press .. reply)
            if stamp then
                timing.push("input", state.map, profile.name, sequence, prepare_start, prepare_return,
                    enqueue_start or 0, stamp(), enqueued and "inline" or reply and "inline_refused" or "no_outcome")
                if timing.native_open then
                    local marks = table.pack(SilverfishTakeNativeGuestLootOpenTiming(sequence))
                    if marks.n == 5 then timing.push("native-open", state.map, profile.name, sequence,
                        table.unpack(marks, 1, marks.n)) end
                end
            end
            if enqueued then return end
"""),
        (fallback, """        local timing = SilverfishPortableCrateTiming
        if timing and timing.map == state.map and timing.crate == profile.name then
            local enqueue_start = SilverfishBridgeProfileStamp()
            local enqueued = SilverfishEnqueueLocalBridgeInput(press)
            timing.push("input", state.map, profile.name, sequence, 0, 0, enqueue_start, SilverfishBridgeProfileStamp(),
                enqueued and "press" or "press_refused")
        else
            SilverfishEnqueueLocalBridgeInput(press)
        end
"""),
    ))


def instrument_crate_outcome_timing(source):
    # Restrict common escrow anchors to the guest-local function body.
    start = "local function local_outcome(fields, state, phase)\n"
    stop = "\nlocal function adopt_outcome("
    prefix, opening, remaining = source.partition(start)
    section, closing, suffix = remaining.partition(stop)
    if not opening or not closing:
        raise ValueError("The local crate outcome boundary changed")
    section = _crate_timing_overlay(section, (
        ("    local profile = loot.profile(state.map, fields[3])\n", """    local timing = SilverfishPortableCrateTiming
    local stamp = timing and timing.map == state.map and timing.crate == fields[3] and SilverfishBridgeProfileStamp
    local started = stamp and stamp()
    local capture_done, export_done
    local profile = loot.profile(state.map, fields[3])
"""),
        ("    local reply = table.pack(SilverfishOpenNativeGuestLootCrate(",
         "    local native_start = stamp and stamp()\n    local reply = table.pack(SilverfishOpenNativeGuestLootCrate("),
        ("    if not reply[1] then\n", "    local native_return = stamp and stamp()\n    if not reply[1] then\n"),
        ("        capture_rows(scope, pool, outputs, items)\n",
         "        capture_rows(scope, pool, outputs, items)\n        capture_done = stamp and stamp()\n"),
        ("        if not ok or #rows ~= #items then error(reason, 0) end\n",
         "        export_done = stamp and stamp()\n        if not ok or #rows ~= #items then error(reason, 0) end\n"),
        ("    retire_items(items)\n", """    retire_items(items)
    if stamp then
        timing.push("outcome", state.map, fields[3], sequence, started, native_start, native_return,
            capture_done or 0, export_done or 0, stamp(), exported and "typed" or "unavailable")
    end
"""),
    ))
    return prefix + opening + section + closing + suffix


def instrument_crate_frame_timing(source):
    anchor = "function projection.frame_reply(fields, state, phase, row)\n"
    return _crate_timing_overlay(source, ((anchor, anchor + """    local timing = SilverfishPortableCrateTiming or SilverfishPortableCratePickupTiming
    if timing and phase == "connected" and timing.map == state.map then
        local started = SilverfishBridgeProfileStamp()
        local ids = {}
        for index = 5, #fields do
            ids[#ids + 1] = fields[index]:match("^([^|]+)") or "-"
        end
        timing.push("frame", state.map, fields[4], fields[1], started, table.concat(ids, "|"))
    end
"""),))


def instrument_crate_status_timing(source):
    anchor = "local function write_status(state, current_phase, failure, fields, pending, crate_diagnostic)\n"
    return _crate_timing_overlay(source, ((anchor, anchor + """    local timing = SilverfishPortableCrateTiming or SilverfishPortableCratePickupTiming
    if timing and current_phase == "connected" and timing.map == state.map then
        timing.push("status", state.map, sequence + 1, SilverfishBridgeProfileStamp(), fields and fields[2] or "-")
    end
"""),))


def instrument_crate_probe_timing(source):
    press = '        local pressed_us = type(SilverfishBridgeProfileStamp) == "function" and SilverfishBridgeProfileStamp()\n'
    modes = '        and mode ~= "discovered" then return end\n'
    motion = '    if mode == "motion" then\n'
    return _crate_timing_overlay(source, (
        (modes, modes.replace('then return end', 'and mode ~= "timing" and mode ~= "pickuptiming" then return end')),
        (press, press + r'''        if mode == "coldpress" and pressed_us then
            local rows = {}
            local package_name = map:match("^(.*)%.[^.]+$")
            local function push(...)
                if #rows < 128 then rows[#rows + 1] = table.concat({...}, "\t") end
            end
            local native_open = type(SilverfishArmNativeGuestLootOpenTiming) == "function"
            if native_open then assert(SilverfishArmNativeGuestLootOpenTiming()) end
            SilverfishPortableCrateTiming = {
                map = package_name, crate = crate:GetFullName(), rows = rows, push = push, last_receipt = 0,
                native_open = native_open,
            }
            push("press", package_name, crate:GetFullName(), pressed_us, native_open and 1 or 0)
        end
'''),
        (motion, r'''    if mode == "timing" then
        ok, result = pcall(function()
            local timing = assert(SilverfishPortableCrateTiming, "The cold crate timing probe is inactive")
            local output = assert(io.open(mailbox .. "/portable-crate-timing.tsv", "wb"))
            output:write(table.concat(timing.rows, "\n"), "\n")
            output:close()
            SilverfishPortableCrateTiming = nil
            SilverfishPortableCratePickupArmed = true
            return "written"
        end)
    elseif mode == "pickuptiming" then
        ok, result = pcall(function()
            local timing = assert(SilverfishPortableCratePickupTiming, "The stock crate pickup timing probe is inactive")
            local output = assert(io.open(mailbox .. "/portable-crate-pickup-timing.tsv", "wb"))
            output:write(table.concat(timing.rows, "\n"), "\n")
            output:close()
            SilverfishPortableCratePickupTiming = nil
            return "written"
        end)
    elseif mode == "motion" then
'''),
    ))


def instrument_crate_pickup_timing(source):
    probe = """            local ok, status = SilverfishProbeNativeInteractInput(pawn:GetAddress(), true)
            local present, current_epoch, current_id, current_actor, after = SilverfishReadNativeGuestDropProjection(item.slot)
"""
    native_press = """    local epoch, id, sequence, preview = SilverfishTakeNativeGuestDropProjectionPress(pawn:GetAddress())
"""
    serial = '            local target = "world-loot:" .. epoch .. ":" .. id .. ":" .. tostring(sequence)\n'
    sound = "                local ok, played = pcall(pickup_audio.preview_item, item.class, pawn, item.x, item.y, item.visual_z)\n"
    sound_marks = ()
    if sound in source:
        sound_marks = ((sound, """                local sound_start = stamp and timing.id == id and timing.sequence == sequence and stamp()
""" + sound + """                if sound_start then
                    timing.push("sound", id, sequence, sound_start, stamp(), ok and played == true and 1 or 0)
                end
"""),)
    else:
        native_press = native_press.replace(", preview = ", " = ")
        serial = serial.replace("local target =", "return")
    present = "    local typed = #fields == 11 and phase == \"connected\"\n"
    retire = "    local removed, outcome = pcall(retire, state, phase, epoch, id)\n"
    import_pickup = "            ok, inventory = pcall(inventory_grant.project_pickup, state, phase, audio_epoch, table.unpack(fields, 8, 11))\n"
    reply = "    return reply\nend\n\nfunction projection.command"
    return _crate_timing_overlay(source, (
        (probe, r'''            local timing
            if phase == "connected" and SilverfishPortableCratePickupArmed and not SilverfishPortableCratePickupTiming then
                local rows = {}
                local function push(...)
                    if #rows < 128 then rows[#rows + 1] = table.concat({...}, "\t") end
                end
                timing = {map = state.map, epoch = epoch, id = id, actor = actor, pawn = pawn:GetAddress(),
                    rows = rows, push = push}
                SilverfishPortableCratePickupTiming = timing
            end
            local pressed = timing and SilverfishBridgeProfileStamp()
''' + probe + '''            if timing then
                if ok and status == "stock_started_consumed" and current_id == id and type(after) == "number" and after > before then
                    SilverfishPortableCratePickupArmed = nil
                    timing.sequence = after
                    timing.push("press", state.map, epoch, id, after, pressed, SilverfishBridgeProfileStamp())
                else
                    SilverfishPortableCratePickupTiming = nil
                end
            end
'''),
        (native_press, """    local timing = SilverfishPortableCratePickupTiming
    local stamp = timing and timing.pawn == pawn:GetAddress() and SilverfishBridgeProfileStamp
    local drain_start = stamp and stamp()
""" + native_press),
        (serial, """            if stamp and timing.id == id and timing.epoch == epoch and timing.sequence == sequence then
                timing.push("drain", id, sequence, drain_start, stamp(), valid(timing.actor) and timing.actor.bHidden and 1 or 0)
            end
""" + serial),
        *sound_marks,
        (present, present + """    local timing = SilverfishPortableCratePickupTiming
    local stamp = timing and phase == "connected" and timing.map == state.map and timing.id == id
        and timing.epoch == epoch and SilverfishBridgeProfileStamp
    local presentation_start = stamp and stamp()
"""),
        (retire, retire + "    local retirement_return = stamp and stamp()\n"),
        (import_pickup, """            if stamp then timing.inventory_guid, timing.audio_epoch = fields[8], audio_epoch end
""" + import_pickup + """            if stamp then timing.inventory_guid, timing.audio_epoch = nil, nil end
"""),
        (reply, """    if stamp then
        timing.push("present", id, fields[1], presentation_start, retirement_return, stamp(), status,
            heard ~= "" and 1 or 0, typed and reply:match("[^|]+$") or "-")
    end
""" + reply),
    ))


def instrument_crate_pickup_input_timing(source):
    anchor = "local function write_interaction(pawn, pickup_source, pressed_component, projected_actor)\n"
    helper = r'''local function enqueue_crate_pickup_trace(record)
    local timing = SilverfishPortableCratePickupTiming
    if not timing then return SilverfishEnqueueLocalBridgeInput(record) end
    local input, epoch, item, serial, suffix = record:match("^interact\t(%d+)\tworld%-loot:(%x+):(%x+):(%d+)([:a-z]*)\n$")
    if epoch ~= timing.epoch or item ~= timing.id or tonumber(serial) ~= timing.sequence
        or (suffix ~= "" and suffix ~= ":heard") then return SilverfishEnqueueLocalBridgeInput(record) end
    local start = SilverfishBridgeProfileStamp()
    local ok = SilverfishEnqueueLocalBridgeInput(record)
    timing.push("enqueue", item, serial, input, start, SilverfishBridgeProfileStamp(), ok == true and 1 or 0,
        suffix == ":heard" and 1 or 0)
    return ok
end

'''
    return _crate_timing_overlay(source, (
        (anchor, helper + anchor),
        ("elseif SilverfishEnqueueLocalBridgeInput(record) ~= true then", "elseif enqueue_crate_pickup_trace(record) ~= true then"),
        ("if SilverfishEnqueueLocalBridgeInput(pending.lines[1]) ~= true then",
         "if enqueue_crate_pickup_trace(pending.lines[1]) ~= true then"),
    ))


def instrument_crate_pickup_inventory_timing(source):
    anchor = "    local ok, outcome = SilverfishImportLocalInventoryPickup(pawn:GetAddress(), save:GetAddress(),\n"
    refresh = "    view.refresh_projected(state, phase, epoch)\n"
    return _crate_timing_overlay(source, (
        (anchor, """    local timing = SilverfishPortableCratePickupTiming
    local stamp = timing and timing.map == state.map and timing.audio_epoch == epoch and timing.inventory_guid == guid
        and SilverfishBridgeProfileStamp
    local import_start = stamp and stamp()
""" + anchor),
        ("    if not ok then return end\n", """    local import_return = stamp and stamp()
    if not ok then
        if stamp then timing.push("inventory", timing.id, guid, import_start, import_return, 0, "refused") end
        return
    end
"""),
        (refresh, refresh + """    if stamp then timing.push("inventory", timing.id, guid, import_start, import_return, stamp(), outcome) end
"""),
    ))


def crate_pickup_timing(rows, identity, receipt, guest_events, request_us, command_return_us, wall_offset_us):
    press, = (row for row in rows if row[0] == "press" and row[3] == identity)
    serial, pressed, verified, _ = map(int, press[4:])
    assert request_us <= pressed <= verified <= command_return_us, press
    drain, = (row for row in rows if row[:3] == ["drain", identity, str(serial)])
    enqueue, = (row for row in rows if row[:3] == ["enqueue", identity, str(serial)] and row[6] == "1")
    native_stamps = {
        "stock_input_verified": verified,
        "native_drain_start": int(drain[3]), "native_drain_return": int(drain[4]),
        "input_enqueue_start": int(enqueue[4]), "input_enqueue_return": int(enqueue[5]),
    }
    values = list(native_stamps.values())
    assert pressed <= min(values) and values == sorted(values), native_stamps
    presentations, imports = ([row for row in rows if row[:2] == [kind, identity]]
                              for kind in ("present", "inventory"))
    for index, row in enumerate(presentations, 1):
        native_stamps.update({
            f"presentation_{index}_start": int(row[3]), f"presentation_{index}_retire_return": int(row[4]),
            f"presentation_{index}_reply": int(row[5]),
        })
    success = [row for row in imports if row[6] in {"added", "present", "merged"}]
    if success:
        inventory = success[0]
        assert inventory[2] == receipt.get("inventory_guid", receipt["guid"]), inventory
        native_stamps.update(inventory_import_start=int(inventory[3]), inventory_import_return=int(inventory[4]),
                             inventory_view_refresh_return=int(inventory[5]))
    operation = receipt["operation_id"]
    events = [row for row in guest_events if row.get("operation_id") == operation]
    sent = [row for row in events if row["event"] == "guest_interaction_sent"]
    received = [row for row in events if row["event"] == "guest_interaction_received" and row["ok"]]
    applied = [row for row in events if row["event"] == "native_pickup_inventory_applied"]
    cues = [row for row in events if row["event"] == "native_pickup_sound_played"]
    finished, = (row for row in events if row["event"] == "local_interaction")
    assert sent and received and len(cues) <= 1, events
    attempts = [row for row in rows if row[:3] == ["sound", identity, str(serial)]]
    assert len(attempts) <= 1, attempts
    early_sound = bool(attempts and attempts[0][5] == "1")
    assert early_sound == (enqueue[7] == "1"), (attempts, enqueue)
    if attempts:
        sound_start, sound_return = map(int, attempts[0][3:5])
        assert native_stamps["native_drain_return"] <= sound_start <= sound_return <= native_stamps["input_enqueue_start"]
        native_stamps.update(pickup_sound_attempt_start=sound_start, pickup_sound_attempt_return=sound_return)
    if early_sound:
        cue, = cues
        assert cue["time_unix"] <= sent[0]["time_unix"] <= receipt["time_unix"], (cue, sent[0], receipt)
        assert all(row[7] == "0" for row in presentations), presentations

    def local_ms(stamp):
        return round((stamp - pressed) / 1000, 3)

    def worker_ms(event):
        return round((event["time_unix"] * 1_000_000 - wall_offset_us - pressed) / 1000, 3)

    return {
        "operation_id": operation, "projection_identity": identity, "native_input_sequence": serial,
        "worker_input_sequence": int(enqueue[3]), "locally_hidden_on_native_drain_return": drain[5] == "1",
        "press_to_native_stage_ms": {label: local_ms(stamp) for label, stamp in native_stamps.items()},
        "press_to_worker_stage_ms": {
            "guest_request_sent": worker_ms(sent[0]), "host_claim_accepted": worker_ms(receipt),
            "guest_claim_reply": worker_ms(received[-1]),
            **({"guest_pickup_sound_receipt": worker_ms(cues[0])} if cues else {}),
            **({"guest_inventory_receipt": worker_ms(applied[0])} if applied else {}),
            "guest_interaction_finished": worker_ms(finished),
        },
        "local_backpack_import": success[0][6] if success else "unobserved",
        "pickup_sound": {"path": "early" if early_sound else "fallback" if cues else "unobserved",
                         "early_attempted": bool(attempts), "worker_cues": len(cues)},
        "presentations": [{"retirement": row[6], "audio_receipt": row[7] == "1", "inventory": row[8]}
                          for row in presentations],
        "world_frames": [{"start_ms": local_ms(int(row[4])), "included_item": identity in row[5].split("|")}
                         for row in rows if row[0] == "frame"],
        "status_frames": [{"start_ms": local_ms(int(row[3])), "action": row[4]}
                          for row in rows if row[0] == "status"],
    }


def instrument_loose_discovery(source):
    anchor = "SilverfishDiscoverLoosePickups(pawn:GetAddress(), current.host)"
    if source.count(anchor) != 1:
        raise ValueError("The loose-item discovery anchor changed")
    source = source.replace(anchor, 'SilverfishProfileCrossroadsCall("loose_discovery", '
                            'SilverfishDiscoverLoosePickups, pawn:GetAddress(), current.host)')
    batch = "sample(current.pawn:GetAddress(), current.host, table.unpack(sources))"
    if batch in source:
        source = source.replace(batch, 'SilverfishProfileCrossroadsCall("authored_pickup_batch", '
                                'sample, current.pawn:GetAddress(), current.host, table.unpack(sources))')
        fallback = "local qualified = refresh_authored_sources(state, phase)"
        assert source.count(fallback) == 1
        source = source.replace(fallback, 'local qualified = SilverfishProfileCrossroadsCall('
                                '"authored_pickup_scalar_fallback", refresh_authored_sources, state, phase)')
    scoped_status = "and publish(state.map, pawn_address, binding.loose_generation)"
    prior_status = "and publish(state.map)"
    if scoped_status not in source:
        assert source.count(prior_status) == 1, "nearby pickup status instrumentation could not find its call site"
        return source.replace(prior_status, 'and SilverfishProfileCrossroadsCall("nearby_loose_status_rows", publish, state.map)')
    assert source.count(scoped_status) == 1
    end = "\nreturn pickup\n"
    assert source.count(end) == 1
    source = source.replace(scoped_status, "and profile_nearby_rows(publish, state.map, pawn_address, binding.loose_generation)")
    return r"""
local profile_nearby_map, profile_nearby_pawn, profile_nearby_generation, profile_nearby_output

local function profile_nearby_rows(publish, map, pawn, generation)
    local output = SilverfishProfileCrossroadsCall("nearby_loose_status_rows", publish, map, pawn, generation)
    profile_nearby_map, profile_nearby_pawn, profile_nearby_generation, profile_nearby_output = map, pawn, generation, output
    return output
end
""" + source.replace(end, r"""
function SilverfishProfileCrossroadsNearbyPickupScope(state)
    local publish = SilverfishNearbyLoosePickupStatusRows
    local pawn = state.local_pawn and state.local_pawn.pawn
    assert(type(publish) == "function" and valid(pawn) and binding and binding.loose_generation
        and state.map == profile_nearby_map and pawn:GetAddress() == profile_nearby_pawn
        and binding.loose_generation == profile_nearby_generation and type(profile_nearby_output) == "string",
        "nearby pickup rows not accepted for the active native scope")
    local map, address, generation = profile_nearby_map, profile_nearby_pawn, profile_nearby_generation
    assert(publish(map, 0, generation) == nil and publish(map, address, generation + 1) == nil
        and publish(map .. "_missing", address, generation) == nil,
        "nearby rows accepted another pawn, generation, or map")
    local count = 0
    local tag = "native-loose-pickup\t" .. map .. "\t"
    for line in profile_nearby_output:gmatch("[^\n]+") do
        assert(line:find(tag, 1, true) == 1, "native nearby pickup row scope differs from its visit")
        count = count + 1
    end
    assert(count <= 48, "nearby pickup status exceeded its existing row bound")
    return ("%d,%d"):format(generation, count)
end

return pickup
""", 1)


def instrument_npc_class_discovery(source):
    anchor = ("local base = class\n"
              "        while valid(base) and not npc_families[base:GetFullName()] do base = base:GetSuperStruct() end")
    if source.count(anchor) != 1:
        raise ValueError("The NPC marker class discovery anchor changed")
    return source.replace(anchor, 'local base = SilverfishProfileCrossroadsCall("npc_marker_class_discovery", function()\n'
                          '            local ancestor = class\n'
                          '            while valid(ancestor) and not npc_families[ancestor:GetFullName()] do\n'
                          '                ancestor = ancestor:GetSuperStruct()\n'
                          '            end\n'
                          '            return ancestor\n'
                          '        end)')


def instrument_shop_discovery(source):
    anchor = "pcall(shop_actors, world)"
    if source.count(anchor) != 1:
        raise ValueError("The stock shop actor discovery anchor changed")
    return source.replace(anchor, 'pcall(SilverfishProfileCrossroadsCall, "stock_shop_discovery", shop_actors, world)')


def instrument_journal_context(source):
    gate = 'and os.getenv("SILVERFISH_COOP_NATIVE_FIXTURES") == "1"'
    call = "local context = host(state, phase)\n    if not context or not same(menu:GetOwningPlayer()"
    if source.count(gate) != 1 or source.count(call) != 1:
        raise ValueError("The stock journal timing anchors changed")
    return source.replace(gate, 'and (os.getenv("SILVERFISH_COOP_NATIVE_FIXTURES") == "1"'
                          ' or os.getenv("SILVERFISH_COOP_TITLE_FIXTURES") == "1")').replace(
        call, call.replace("host(state, phase)", 'SilverfishProfileCrossroadsCall("journal_host_context", host, state, phase)'))


def instrument_host_drop_context(source):
    anchor = "host_save.canonical_host(state, phase)"
    if source.count(anchor) != 1:
        raise ValueError("The host drop context timing anchor changed")
    source = source.replace(anchor, 'SilverfishProfileCrossroadsCall('
                            '"host_drop_context", host_save.canonical_host, state, phase)')
    reuse = "local pawn = refreshed and binding.pawn or context(state, phase)"
    if reuse in source:
        source = ("local function checked_drop_pawn(scope) return scope.pawn end\n" + source)
        source = source.replace(reuse, 'local pawn = refreshed and SilverfishProfileCrossroadsCall('
                                '"host_drop_reused", checked_drop_pawn, binding) or context(state, phase)')
    return source


def instrument_world_scene(source):
    native_call = '    local read_native = SilverfishReadNativeWorldSceneRows\n'
    if native_call not in source:
        return source
    start = '\nlocal function world_rows(state, phase, status_row)\n'
    finish = '    cached_rows, cached_time, cached_world = rows, now, world_address\n'
    fallback = '            scene_read, scene_error = pcall(append_scene, rows, status_row, state.map, instance)\n'
    stop = '\nreturn native_world\n'
    assert all(source.count(anchor) == 1 for anchor in (start, finish, fallback, stop))
    source = source.replace(start, '\nlocal profiled_scene\n' + start)
    source = source.replace(native_call, '    local scene_start = #rows + 1\n' + native_call)
    source = source.replace(fallback, fallback + r'''
            if scene_read then
                profiled_scene = {map = state.map, world = world_address, mode = "fallback",
                    block = table.concat(rows, "\n", scene_start)}
            end
''')
    source = source.replace(finish, '''
    if type(scene) == "string" and scene ~= "" then
        profiled_scene = {map = state.map, world = world_address, mode = "native", block = scene}
    end
''' + finish)
    return source.replace(stop, r"""
function SilverfishProfileCrossroadsWorldScene(state, current_phase, row)
    local read = SilverfishReadNativeWorldSceneRows
    assert(type(read) == "function", "missing native world scene reader")
    local pawn = host_pawn(state, current_phase)
    assert(pawn, "world scene probe needs the active stock host pawn")
    local world_address = pawn:GetWorld():GetAddress()
    local observed = profiled_scene
    if not observed or observed.map ~= state.map or observed.world ~= world_address then return "pending" end
    local address, map = pawn:GetAddress(), state.map
    local instance = game_instance(pawn)
    local function native() return read(address, map) end
    local function stock()
        local rows = {}
        append_scene(rows, row, map, instance)
        return table.concat(rows, "\n")
    end
    local expected = stock()
    local actual = native()
    assert(read(address + 1, map) == nil and read(address, map .. "_Missing") == nil,
        "native scene reader accepted a wrong pawn or area")
    local tags, lines = {}, {}
    for line in expected:gmatch("[^\n]+") do lines[#lines + 1] = line end
    for index, line in ipairs(lines) do tags[index] = line:match("^[^\t]+") end
    assert(tags[1] == "native-rule" and tags[#tags] == "native-scene" and #tags > 2,
        "stock world scene did not contain rules and a scene row")
    local function layout(block)
        local result = {}
        for line in block:gmatch("[^\n]+") do result[#result + 1] = line:match("^[^\t]+") end
        return table.concat(result, ",")
    end
    assert(layout(observed.block) == table.concat(tags, ","),
        "normal world status did not produce the stock scene row layout")
    if actual == nil then
        assert(observed.mode == "fallback", "native scene declined with no same-world stock fallback")
        return ("fallback,%d,%d"):format(#lines, #expected)
    end
    if observed.mode ~= "native" then return "pending" end
    if actual ~= expected then
        local index = 1
        for line in actual:gmatch("[^\n]+") do
            assert(lines[index] == line, "native world scene differs from stock at row " .. index
                .. " [" .. tostring(lines[index]) .. "] [" .. line .. "]")
            index = index + 1
        end
        error("native world scene bytes differ after row " .. (index - 1), 0)
    end
    local count = 32
    local native_ms, lua_ms, native_kib, lua_kib = SilverfishProfileCrossroadsCompare(count, native, stock)
    return ("native,%d,%d,%d,%.3f,%.3f,%.3f,%.3f"):format(
        #lines, #expected, count, native_ms, lua_ms, native_kib, lua_kib)
end

return native_world
""")


async def read_world_scene(command, host):
    deadline = time.monotonic() + 8
    while True:
        reply = await command(host, "worldscene")
        if reply == "unavailable":
            return None
        if reply != "pending":
            break
        assert time.monotonic() < deadline, "Host world scene was never published for the profiled visit"
        await asyncio.sleep(0.2)
    parts = reply.split(",")
    assert parts[0] in ("native", "fallback"), reply
    mode, rows, encoded_bytes = parts[:3]
    assert int(rows) > 2 and int(encoded_bytes) > 0, reply
    result = {"mode": mode, "rows": int(rows), "bytes": int(encoded_bytes),
              "normal_world_status_observed": True, "wrong_pawn_refused": True, "wrong_map_refused": True}
    if mode == "native":
        count, native_ms, lua_ms, native_kib, lua_kib = map(float, parts[3:])
        result.update(bytes_match=True, passes_per_reader=int(count), native_ms=native_ms, lua_ms=lua_ms,
                      native_heap_growth_kib=native_kib, lua_heap_growth_kib=lua_kib)
    return result



def instrument_pause_scope(source):
    if "SilverfishReadNativePauseDriver" not in source:
        return source
    declaration = "\nlocal function context(state, phase)\n"
    call = "\nfunction pause.sync(state, phase)\n    local scene = context(state, phase)\n"
    success = """            if driver then
                return {world = world, driver = driver, controller = controller, pawn = pawn, role = role,
                    world_id = world_id, controller_id = controller_id, pawn_id = pawn_id}
            end
"""
    stop = "\nreturn pause\n"
    assert all(source.count(anchor) == 1 for anchor in (declaration, call, success, stop))
    source = source.replace(declaration, "\nlocal observed_native_pause\nlocal function context(state, phase, from_sync)\n")
    source = source.replace(call, call.replace("context(state, phase)", "context(state, phase, true)"))
    source = source.replace(success, """            if driver then
                local scene = {world = world, driver = driver, controller = controller, pawn = pawn, role = role,
                    world_id = world_id, controller_id = controller_id, pawn_id = pawn_id}
                if from_sync then observed_native_pause = scene end
                return scene
            end
""")
    return source.replace(stop, r"""

function SilverfishProfilePauseScope(state, phase)
    local read = assert(SilverfishReadNativePauseDriver, "native pause reader is unavailable")
    local stock = assert(context_lua(state, phase), "stock pause scope unavailable")
    local world, controller, pawn, map = stock.world_id, stock.controller_id, stock.pawn_id, state.map
    local guest = stock.role == "guest"
    local driver = read(world, controller, pawn, map, guest)
    assert(same(driver, stock.driver), "native pause driver differs from the qualified stock driver")
    local observed = observed_native_pause
    if not observed or observed ~= active_scene or not observed.generation
        or not same(observed.driver, driver) or observed.world_id ~= world
        or observed.controller_id ~= controller or observed.pawn_id ~= pawn then return "pending" end
    local compact = context(state, phase)
    assert(compact and compact.role == stock.role and same(compact.world, stock.world)
        and same(compact.controller, stock.controller) and same(compact.pawn, stock.pawn)
        and same(compact.driver, stock.driver), "native pause scene differs from stock")
    assert(read(world + 1, controller, pawn, map, guest) == nil
        and read(world, controller + 1, pawn, map, guest) == nil
        and read(world, controller, pawn + 1, map, guest) == nil
        and read(world, controller, pawn, map .. "_Missing", guest) == nil
        and read(world, controller, pawn, map, not guest) == nil,
        "native pause reader accepted another world, player, or role")
    local count = 32
    local native_ms, lua_ms, native_kib, lua_kib = SilverfishProfileCrossroadsCompare(
        count, function() return context(state, phase) end, function() return context_lua(state, phase) end)
    return ("%s,%s,%d,%.3f,%.3f,%.3f,%.3f"):format(stock.role, observed.generation,
        count, native_ms, lua_ms, native_kib, lua_kib)
end

return pause
""")


async def read_pause_scope(command, seats):
    async def sample(seat, role):
        deadline = time.monotonic() + 8
        while (reply := await command(seat, "pausescope")) == "pending":
            assert time.monotonic() < deadline, f"No ordinary native pause scope for {role}"
            await asyncio.sleep(.15)
        if reply == "unavailable":
            return None
        assert not reply.startswith("pause scope comparison failed"), (role, reply)
        owner, generation, count, native_ms, lua_ms, native_kib, lua_kib = reply.split(",")
        assert owner == role and TOKEN.fullmatch(generation) and generation != "0" * 32 and int(count) == 32, reply
        return {"native_pause_generation": generation, "normal_native_scope_armed": True,
                "matched_stock_driver_and_seat": True, "wrong_world_player_map_and_role_refused": True,
                "passes_per_reader": int(count), "native_ms": float(native_ms), "lua_ms": float(lua_ms),
                "native_heap_growth_kib": float(native_kib), "lua_heap_growth_kib": float(lua_kib)}

    replies = await asyncio.gather(*(sample(seat, role) for role, seat in seats.items()))
    if all(reply is None for reply in replies):
        return {}
    assert all(replies), replies
    return dict(zip(seats, replies, strict=True))


def instrument_host_weather(source):
    if "SilverfishReadNativeHostWeather" not in source:
        return source
    declaration = "\nfunction view.observe(state, phase)\n"
    branch = "        if report then return append_storm(report, { world = state.world, day = day }) end\n"
    stop = "\nreturn view\n"
    assert all(source.count(anchor) == 1 for anchor in (declaration, branch, stop))
    source = source.replace(declaration, "\nlocal last_native_host_weather\n" + declaration)
    source = source.replace(branch, """        if report then
            last_native_host_weather = report
            return append_storm(report, { world = state.world, day = day })
        end
""")
    return source.replace(stop, r"""

function SilverfishProfileHostWeather(state, phase, timed)
    local read = assert(SilverfishReadNativeHostWeather, "missing native host weather reader")
    local profile = assert(profiles[state.map], "no authored weather profile")
    local pawn, world = state.local_pawn.pawn, state.world
    local world_address, pawn_address = world:GetAddress(), pawn:GetAddress()
    local actual, day = read(world_address, pawn_address, profile)
    assert(actual and valid(day), "native reader refused the live authored host weather: " .. tostring(day))
    local current = context(state, phase)
    assert(same(day, current.day), "native reader returned a different authored day actor")
    local stock = observe_lua(state, phase)
    local names = {"map", "actor", "sun_visible"}
    for _, key in ipairs(names) do
        assert(stock[key] == actual[key], "native host weather differs from stock: " .. key)
    end
    local values = {"pitch", "yaw", "roll", "sun_x", "sun_y", "sun_z", "sun_intensity", "game_seconds",
        "sky_r", "sky_g", "sky_b", "fog_density", "fog_falloff", "cloud_bottom_km", "cloud_height_km",
        "cloud_density_offset", "rain_intensity", "rain_x", "rain_y", "rain_z"}
    for _, key in ipairs(values) do
        assert(type(stock[key]) == "number" and type(actual[key]) == "number"
            and math.abs(stock[key] - actual[key]) <= .00001,
            "native host weather differs from stock: " .. key .. " " .. tostring(actual[key]) .. " / " .. tostring(stock[key]))
    end
    local wrong_profile = {}
    for key, value in pairs(profile) do wrong_profile[key] = value end
    wrong_profile.day = profile.day .. "_Missing"
    assert(read(world_address + 1, pawn_address, profile) == nil
        and read(world_address, pawn_address + 1, profile) == nil
        and read(world_address, pawn_address, wrong_profile) == nil, "native host weather accepted another scope")
    local published = last_native_host_weather
    if not published or published.map ~= state.map or published.actor ~= actual.actor
        or math.abs(published.rain_intensity - actual.rain_intensity) > .001 then return "pending" end
    local count, native_ms, lua_ms, native_kib, lua_kib = 0, 0, 0, 0, 0
    if timed then
        count = 32
        native_ms, lua_ms, native_kib, lua_kib = SilverfishProfileCrossroadsCompare(count,
            function() return view.observe(state, phase) end, function() return observe_lua(state, phase) end)
    end
    return ("%d,%d,%.9g,%.3f,%.3f,%.3f,%.3f"):format(
        count, #names + #values, actual.rain_intensity, native_ms, lua_ms, native_kib, lua_kib)
end

return view
""")


async def read_host_weather_observation(host, probe, area, *, rain_intensity=None):
    action = "hostweather" if rain_intensity is None else "hostwet"
    deadline = time.monotonic() + 8
    while True:
        reply = await session_profile_request(host, probe, action)
        if reply == "unavailable":
            return None
        if reply != "pending":
            break
        assert time.monotonic() < deadline, "No ordinary native host weather publication for this authored state"
        await asyncio.sleep(.15)
    assert not reply.startswith("host weather parity failed"), reply
    count, fields, rain, native_ms, lua_ms, native_kib, lua_kib = map(float, reply.split(","))
    assert int(fields) == 23 and int(count) == (32 if rain_intensity is None else 0), reply
    if rain_intensity is not None:
        assert math.isclose(rain, rain_intensity, abs_tol=.001), reply

    def report(frame):
        seen = frame.get("game", {}).get("native_world_view", {})
        return (seen.get("map") == area and seen.get("mode") == "sample"
                and math.isclose(seen.get("rain_intensity", -1), rain, abs_tol=.001))

    await wait_resident_status(host.campaign / "run", report, timeout=8)
    result = {"compared_fields": int(fields), "rain_intensity": rain, "matched_stock_values": True,
              "wrong_world_pawn_and_profile_refused": True, "ordinary_native_publication": True}
    if count:
        result.update(passes_per_reader=int(count), native_ms=native_ms, lua_ms=lua_ms,
                      native_heap_growth_kib=native_kib, lua_heap_growth_kib=lua_kib)
    return result


def instrument_weather_status(source):
    source = instrument_host_weather(source)
    previous, boundary, status = source.partition("function view.status(state, phase)")
    anchor = "local actual = readback(current, frame, lease.saved_seconds)"
    if not boundary or status.count(anchor) != 1:
        raise ValueError("The guest weather status timing anchor changed")
    source = previous + boundary + status.replace(
        anchor, 'local actual = SilverfishProfileCrossroadsCall('
        '"weather_status_readback", readback, current, frame, lease.saved_seconds)')
    if "local function lease_time_lua(" not in source:
        return source
    component_probe = ""
    component_branch = ("        and SilverfishVerifyNativeGuestWeatherComponents(table.unpack(lease.native_component_args)) == true then\n"
                        "        return true\n")
    if component_branch in source:
        marker = "\nlocal function lease_components_current()\n"
        assert source.count(marker) == source.count(component_branch) == 1
        source = source.replace(marker, "\nlocal profiled_guest_weather_scope\n" + marker)
        source = source.replace(component_branch, component_branch.replace(
            "        return true", "        profiled_guest_weather_scope = lease.native_component_args\n        return true"))
        component_probe = """
    local qualify = assert(SilverfishVerifyNativeGuestWeatherComponents, "missing native weather component qualifier")
    local scope = assert(lease.native_component_args, "no applied guest weather components")
    local observed = assert(profiled_guest_weather_scope, "ordinary guest weather did not use the native qualifier")
    assert(#scope == 12 and #observed == #scope, "expected all applied sun, fog, and cloud components")
    for index, identity in ipairs(scope) do
        assert(observed[index] == identity, "ordinary guest weather qualified another component scope")
    end
    local function native_components() return qualify(table.unpack(scope)) end
    assert(native_components() == true and lease_components_current_lua() == true
        and lease_components_current() == true, "native and stock guest weather qualification differ")
    assert(qualify(table.unpack(scope, 1, 7)) == true, "native daylight-only qualification refused")
    local wrong = {table.unpack(scope)}
    for index, identity in ipairs(scope) do
        if type(identity) == "number" then
            wrong[index] = identity + 1
            assert(qualify(table.unpack(wrong)) == nil, "native weather accepted a stale component address: " .. index)
            wrong[index] = identity
        end
    end
    local wrong_profile = {}
    for key, value in pairs(scope[3]) do wrong_profile[key] = value end
    wrong_profile.day = wrong_profile.day .. "_Missing"
    wrong[3] = wrong_profile
    assert(qualify(table.unpack(wrong)) == nil, "native weather accepted a different authored profile")
    local component_count = 64
    local cn, cl, ckn, ckl = SilverfishProfileCrossroadsCompare(
        component_count, native_components, lease_components_current_lua)
    component_suffix = (",%d,%d,%.3f,%.3f,%.3f,%.3f"):format(#scope, component_count, cn, cl, ckn, ckl)
"""
    stop = "\nreturn view\n"
    assert source.count(stop) == 1
    return source.replace(stop, """
function SilverfishProfileCrossroadsWeatherLease(state, phase)
    local read = SilverfishReadNativeWeatherLeaseTime
    assert(type(read) == "function", "missing native weather lease reader")
    assert(lease and lease.native_clock_args and phase == "connected", "no applied guest weather lease")
    local current = lease.context
    local args = lease.native_clock_args
    local function native()
        local ok, seconds = pcall(read, table.unpack(args))
        if ok and bounded(seconds, 0, max_seconds) then return seconds end
    end
    local function stock() return lease_time_lua(current) end
    local expected = stock()
    assert(type(expected) == "number" and native() == expected and lease_time(state, phase) == expected,
        "native guest weather lease differs from the current stock clock")
    local wrong = {table.unpack(args)}
    for index, address in ipairs(args) do
        wrong[index] = address + 1
        assert(read(table.unpack(wrong)) == nil, "native weather lease accepted another identity: " .. index)
        wrong[index] = address
    end
    local expires = lease.expires
    lease.expires = expected
    local ok, expired = pcall(lease_time, state, phase)
    lease.expires = expires
    assert(ok and expired == nil, "weather wrapper accepted an expired render lease")
    local count = 64
    local native_ms, lua_ms, native_kib, lua_kib = SilverfishProfileCrossroadsCompare(count, native, stock)
    local component_suffix = ""
""" + component_probe + """
    return ("%d,%.3f,%.3f,%.3f,%.3f"):format(count, native_ms, lua_ms, native_kib, lua_kib) .. component_suffix
end

return view
""", 1)


def instrument_death_poll(source):
    anchor = "pcall(SilverfishTakeScopedNativeDeathHit, record.address, scope_token)"
    if source.count(anchor) != 2:
        raise ValueError("The scoped death receipt timing anchor changed")
    return source.replace(anchor, 'pcall(SilverfishProfileCrossroadsCall, "death_pawn_receipt", '
                          'SilverfishTakeScopedNativeDeathHit, record.address, scope_token)', 1)


def instrument_spawn_context(source):
    anchor = "pcall(host_context, state, phase)"
    if source.count(anchor) != 1:
        raise ValueError("The stock spawn status timing anchor changed")
    return source.replace(anchor, 'pcall(SilverfishProfileCrossroadsCall, "roster_spawn_qualify", host_context, state, phase)')


def instrument_ready_roster(source):
    if "SilverfishObserveNativeHostRoster" not in source:
        return source
    anchor = "function native_roster.rows(state, phase, status_row)\n"
    if source.count(anchor) != 1:
        raise ValueError("The stock roster timing anchor changed")
    reference = (Path(__file__).resolve().parents[1] / "mod/SilverfishCoop/Scripts/native_roster_source.lua").read_text(
        encoding="utf-8")
    fixture = "local exact_census = (function()\n" + reference + "\nend)()\n" + """
local roster_sample

function SilverfishProfileReadyRoster()
    local state, stamp = assert(roster_sample), SilverfishBridgeProfileStamp
    local fast, exact = assert(census(state), "native roster was not used"), assert(exact_census(state))
    assert(fast.world == exact.world and fast.driver == exact.driver and fast.driver_name == exact.driver_name)
    assert(#fast.guests == #exact.guests and #fast.guests > 0)
    for index, guest in ipairs(fast.guests) do
        local other = exact.guests[index]
        assert(guest.address == other.address and guest.name == other.name and guest.status == other.status
            and guest.pawn == other.pawn and guest.controller == other.controller
            and guest.pawn_object:GetAddress() == other.pawn_object:GetAddress())
    end
    local world, pawn, controller = state.world, state.local_pawn.pawn, state.controller
    local observe = SilverfishObserveNativeHostRoster
    assert(observe(world, "/Game/Classes/Maps/MainMenu_P", controller, pawn, state.clients) == nil
        and observe(world, state.map, pawn, controller, state.clients) == nil
        and observe(world, state.map, controller, pawn, state.clients + 1) == nil)
    local function measure(read)
        local heap, started = collectgarbage("count"), stamp()
        for _ = 1, 16 do assert(read(state)) end
        return (stamp() - started) / 1000, collectgarbage("count") - heap
    end
    local running = collectgarbage("isrunning")
    collectgarbage("stop")
    local ok, answer = pcall(function()
        local native1, native_heap1 = measure(census)
        local lua1, lua_heap1 = measure(exact_census)
        local lua2, lua_heap2 = measure(exact_census)
        local native2, native_heap2 = measure(census)
        return ("%d,%d,%.3f,%.3f,%.3f,%.3f"):format(#fast.guests, 32,
            native1 + native2, lua1 + lua2, native_heap1 + native_heap2, lua_heap1 + lua_heap2)
    end)
    if running then collectgarbage("restart") end
    assert(ok, answer)
    return answer
end

"""
    return source.replace(anchor, fixture + anchor + '    if phase == "hosting" then roster_sample = state end\n')


def instrument_flashlight_scope(source):
    previous, boundary, sync = source.partition("function flashlight.sync(state, phase)")
    body, next_function, rest = sync.partition("function flashlight.command(")
    anchor = "scope(state, phase)"
    if not boundary or not next_function or body.count(anchor) != 1:
        raise ValueError("The flashlight scope timing anchor changed")
    return previous + boundary + body.replace(
        anchor, 'SilverfishProfileCrossroadsCall("flashlight_sync_scope", scope, state, phase)') + next_function + rest


def instrument_avatar_gait(source):
    advance = "current = SilverfishAdvanceNativeRemoteGait("
    boundary = "\nreturn gait\n"
    if source.count(advance) != 1 or source.count(boundary) != 1:
        raise ValueError("The native gait timing anchors changed")
    witness = """
local gait_writes, posture_writes, refused, fallback = 0, 0, 0, 0
local function profile_advance(world, pawn, pivot, instance, asset, ground, value)
    local result = SilverfishProfileCrossroadsCall("avatar.gait.native", SilverfishAdvanceNativeRemoteGait,
        world, pawn, pivot, instance, asset, ground, value)
    if result == nil then
        fallback = fallback + 1
    elseif result == false then
        refused = refused + 1
    elseif value ~= nil then
        if ground then gait_writes = gait_writes + 1 else posture_writes = posture_writes + 1 end
    end
    return result
end

function SilverfishProfileAvatarGaitCounts()
    return ("%d,%d,%d,%d"):format(gait_writes, posture_writes, refused, fallback)
end

"""
    source = source.replace("function gait.advance(entry, now)", witness + "function gait.advance(entry, now)")
    source = source.replace(advance, "current = profile_advance(")
    return source.replace(boundary, """
function SilverfishProfileAvatarGaitWrite(entry)
    local state = entry.gait_blend
    local native, stamp = SilverfishAdvanceNativeRemoteGait, SilverfishBridgeProfileStamp
    if not state or not entry.head_pivot_path or entry.pose_transition or state.from or type(native) ~= "function" then
        return
    end
    local world, pawn, pivot, instance, asset = entry.world, entry.pawn_address, entry.head_pivot_path,
        state.instance, state.asset
    local value = state.value
    local function stock() return advance_stock(entry, state, true, value) end
    local function scoped() return native(world, pawn, pivot, instance, asset, true, value) end
    assert(stock() and scoped() == true, "native gait could not advance the installed blend")
    assert(native(world + 1, pawn, pivot, instance, asset, true, value) == nil,
        "native gait accepted the wrong world")
    assert(native(world, pawn, pivot, instance + 1, asset, true, value) == false
        and native(world, pawn, pivot, instance, asset + 1, true, value) == false,
        "native gait accepted a replaced animation driver")
    local function measure(write)
        local heap, started = collectgarbage("count"), stamp()
        for _ = 1, 64 do assert(write()) end
        return (stamp() - started) / 1000, collectgarbage("count") - heap
    end
    local running = collectgarbage("isrunning")
    collectgarbage("stop")
    local ok, result = pcall(function()
        local native_ms, native_kib = measure(scoped)
        local lua_ms, lua_kib = measure(stock)
        return ("%.3f,%.3f,%.3f,%.3f"):format(native_ms, lua_ms, native_kib, lua_kib)
    end)
    if running then collectgarbage("restart") end
    assert(ok, result)
    return result
end

return gait
""")


def instrument_avatar_appearance(source):
    boundary = "\nreturn view\n"
    if source.count(boundary) != 1:
        raise ValueError("The avatar appearance comparison anchor changed")
    return source.replace(boundary, """
function SilverfishProfileAppearanceEdits(character, check)
    local function edit(set, original, changed)
        local _, before = view.observe(character)
        local ok, result = pcall(function()
            set(changed)
            check(before)
        end)
        set(original)
        assert(ok, result)
    end
    local skin = character[color_fields[1]]
    edit(function(value) skin.R = value end, skin.R, skin.R == .25 and .75 or .25)
    local eye = character[eye_field]
    edit(function(value) character[eye_field] = value end, eye, eye == 1 and 2 or 1)
    local head = asset_fields[1][1]
    local mesh = character[head]
    assert(valid(mesh), "The stock test character needs a head asset")
    edit(function(value) character[head] = value end, mesh, nil)
end

return view
""")


def instrument_avatar_observer(source):
    front, boundary, rest = source.partition("local function observe(state, phase)\n")
    observe, following, after = rest.partition("local function attach_component(")
    if not boundary or not following:
        raise ValueError("The host avatar observation timing anchors changed")
    for label, call in (("outfit", "worn"), ("guest_context", "guest_save.observed_item_context"),
                        ("observe_motion", "observe_motion")):
        anchor = call + "("
        if observe.count(anchor) != (2 if label == "outfit" else 1):
            raise ValueError(f"The host avatar observation call changed: {call}")
        observe = observe.replace(anchor, f'SilverfishProfileCrossroadsCall("avatar.{label}", {call}, ')
    for label, call in (("observe_appearance", "observe_appearance"), ("observe_weapon", "weapon_view.observe")):
        anchor = f"pcall({call}, "
        if observe.count(anchor) != 1:
            raise ValueError(f"The host avatar observation callback changed: {call}")
        observe = observe.replace(anchor, f'pcall(SilverfishProfileCrossroadsCall, "avatar.{label}", {call}, ')
    source = (front + "local avatar_motion_sample\n" + boundary
              + '    avatar_motion_sample = phase == "hosting" and state or nil\n' + observe + following + after)
    start, boundary, rest = source.partition("function avatar.animate_head(")
    observer, end, after = rest.partition("local function create(entry)")
    if not boundary or not end:
        raise ValueError("The remote avatar observer timing anchors changed")
    for call in ("stock_seconds", "read_base_aim", "aim_head", "character_view.align_tail", "gait.advance",
                 "weapon_view.rifle_idle"):
        anchor = call + "("
        if observer.count(anchor) != 1:
            raise ValueError(f"The remote avatar observer call changed: {call}")
        observer = observer.replace(anchor, f'SilverfishProfileCrossroadsCall("avatar.{call}", {call}, ')
    source = start + boundary + observer + end + after
    start, boundary, rest = source.partition("function avatar.sync(")
    sync, end, after = rest.partition("local function read_visors(")
    if not boundary or not end:
        raise ValueError("The remote avatar sync timing anchors changed")
    for call in ("observe", "apply_locomotion", "character_view.apply", "weapon_view.apply", "stock_seconds"):
        anchor = call + "("
        if sync.count(anchor) != 1:
            raise ValueError(f"The remote avatar sync call changed: {call}")
        sync = sync.replace(anchor, f'SilverfishProfileCrossroadsCall("avatar.{call}", {call}, ')
    source = start + boundary + sync + end + after
    outfit_expected = 'sample, "outfit")' in source
    fixture = ('local profile_outfit_expected = ' + ('true' if outfit_expected else 'false') + '\n' + """
function SilverfishProfileAvatarAppearance()
    local matches, stamp = SilverfishNativeAvatarAppearanceMatches, SilverfishBridgeProfileStamp
    local state = avatar_motion_sample
    if not state or #state.pawns < 2 or type(matches) ~= "function" then return "unavailable" end
    local world = state.world:GetAddress()
    local function measure(reader, expected)
        local heap, started = collectgarbage("count"), stamp()
        for _ = 1, 128 do assert(reader() == expected) end
        return (stamp() - started) / 1000, collectgarbage("count") - heap
    end
    local function compare(pawn)
        local address = pawn:GetAddress()
        local sample = assert(observed_characters[address], "Missing qualified appearance sample")
        local save = sample.save
        local save_address = save:GetAddress()
        local seat = pawn:IsLocallyControlled() and "host" or "guest"
        local matched, reason = matches(world, address, save_address, sample, true)
        assert(matched == true, ("Native appearance %s comparison failed: %s (%s)"):format(seat,
            tostring(matched), tostring(reason)))
        assert(matches(world + 1, address, save_address, sample) == nil
            and matches(world, address + 1, save_address, sample) == nil
            and matches(world, address, save_address + 1, sample) == nil,
            "Native appearance accepted the wrong world, pawn, or save")
        local expected = sample.model
        local function fast() return observe_appearance(world, address, save, sample) end
        local function stock() return character_view.observe(save.Character, sample) end
        SilverfishProfileAppearanceEdits(save.Character, function(before)
            assert(before.model == expected)
            assert(matches(world, address, save_address, before) == false, "Native appearance missed an in-place change")
            local edited, updated = observe_appearance(world, address, save, before)
            assert(edited ~= expected and edited == character_view.observe(save.Character), "Edited appearance mismatch")
            assert(matches(world, address, save_address, updated) == true)
        end)
        assert(matches(world, address, save_address, sample) == true, "Appearance edits were not restored")
        local native_ms, native_kib = measure(fast, expected)
        local lua_ms, lua_kib = measure(stock, expected)
        local appearance = ("%s,%.3f,%.3f,%.3f,%.3f"):format(seat, native_ms, lua_ms, native_kib, lua_kib)
        if not profile_outfit_expected then return appearance end
        local function native_outfit() return matches(world, address, save:GetAddress(), sample, "outfit") end
        local function stock_outfit()
            return matches(world, address, save:GetAddress(), sample),
                worn(save.PlayerArmor), worn(save.PlayerHelmet), not valid(pawn.EquipedItem)
        end
        local outfit_matches, native_body, native_helmet, unarmed = native_outfit()
        local stock_matches, body, helmet, stock_unarmed = stock_outfit()
        assert(outfit_matches == stock_matches and body == native_body and helmet == native_helmet
            and type(unarmed) == "boolean" and (not unarmed or stock_unarmed),
            "native avatar outfit or positive unarmed proof differs from stock")
        assert(matches(world + 1, address, save_address, sample, "outfit") == nil
            and matches(world, address, save_address + 1, sample, "outfit") == nil,
            "native avatar outfit accepted another world or save")
        local count = 128
        local outfit_ms, old_ms, outfit_kib, old_kib =
            SilverfishProfileCrossroadsCompare(count, native_outfit, stock_outfit)
        return appearance .. (",%d,%.3f,%.3f,%.3f,%.3f,%s,%s,%d"):format(count, outfit_ms, old_ms,
            outfit_kib, old_kib, body, helmet, unarmed and 1 or 0)
    end
    local running = collectgarbage("isrunning")
    collectgarbage("stop")
    local ok, result = pcall(function()
        local rows = {}
        for _, detail in ipairs(state.pawns) do rows[#rows + 1] = compare(detail.pawn) end
        return table.concat(rows, ";")
    end)
    if running then collectgarbage("restart") end
    assert(ok, result)
    return result
end

function SilverfishProfileAvatarGait()
    for _, entry in pairs(avatars) do
        local result = SilverfishProfileAvatarGaitWrite(entry)
        if result then return result end
    end
    return "unavailable"
end

function SilverfishProfileAvatarMotion()
    local native, stamp = SilverfishReadNativeAvatarMotion, SilverfishBridgeProfileStamp
    local state = avatar_motion_sample
    if not state or #state.pawns < 2 or type(native) ~= "function" then return "unavailable" end
    local world = state.world:GetAddress()
    local function measure(reader)
        local heap, started = collectgarbage("count"), stamp()
        for _ = 1, 128 do reader() end
        return (stamp() - started) / 1000, collectgarbage("count") - heap
    end
    local function compare(pawn)
        local address = pawn:GetAddress()
        local function stock() return stock_motion(pawn) end
        local function sample() return native(world, address) end
        local aiming, sprinting, moving = stock()
        local observed_aim, observed_sprint, observed_move = sample()
        assert(aiming == observed_aim and sprinting == observed_sprint and moving == observed_move,
            "avatar motion differed from stock")
        assert(native(world + 1, address) == nil and native(world, address + 1) == nil,
            "avatar motion accepted the wrong scope")
        local native_ms, native_kib = measure(sample)
        local lua_ms, lua_kib = measure(stock)
        local seat = pawn:IsLocallyControlled() and "host" or "guest"
        return ("%s,%.3f,%.3f,%.3f,%.3f,%d,%d,%d"):format(seat, native_ms, lua_ms, native_kib, lua_kib,
            aiming and 1 or 0, sprinting and 1 or 0, moving and 1 or 0)
    end
    local running = collectgarbage("isrunning")
    collectgarbage("stop")
    local ok, result = pcall(function()
        local rows = {}
        for _, detail in ipairs(state.pawns) do rows[#rows + 1] = compare(detail.pawn) end
        return table.concat(rows, ";")
    end)
    if running then collectgarbage("restart") end
    assert(ok, result)
    return result
end

function SilverfishProfileAvatarClock()
    local native, stamp = SilverfishReadNativeAvatarSeconds, SilverfishBridgeProfileStamp
    if type(native) ~= "function" then return "unavailable" end
    for _, entry in pairs(avatars) do
        local world = valid(entry.pawn) and entry.pawn:GetWorld()
        local clock = StaticFindObject(gameplay_statics)
        if valid(world) and valid(clock) and entry.world == world:GetAddress() then
            local address = entry.world
            local function stock() return clock:GetRealTimeSeconds(world) end
            local function sample() return native(address) end
            local expected = stock()
            assert(sample() == expected and native(address + 1) == nil, "avatar clock did not qualify the current world")
            local function measure(reader)
                local heap, started = collectgarbage("count"), stamp()
                for _ = 1, 128 do reader() end
                return (stamp() - started) / 1000, collectgarbage("count") - heap
            end
            local running = collectgarbage("isrunning")
            collectgarbage("stop")
            local ok, result = pcall(function()
                local native_ms, native_kib = measure(sample)
                local lua_ms, lua_kib = measure(stock)
                return ("%.3f,%.3f,%.3f,%.3f"):format(native_ms, lua_ms, native_kib, lua_kib)
            end)
            if running then collectgarbage("restart") end
            assert(ok, result)
            return result
        end
    end
    return "unavailable"
end

function SilverfishProfileRemoteHeadRotation()
    local native, stamp = SilverfishWriteNativeRemoteHeadRotation, SilverfishBridgeProfileStamp
    if type(native) ~= "function" then return "unavailable" end
    for address, entry in pairs(avatars) do
        local pivot = entry.head_pivot
        if valid(pivot) and valid(entry.pawn) then
            local path = pivot:GetFullName():match("^SceneComponent (%S+)$")
            local original = pivot:K2_GetComponentRotation()
            local function stock(pitch, yaw, roll)
                pivot:K2_SetWorldRotation({Pitch = pitch, Yaw = yaw, Roll = roll}, false, {}, true)
            end
            local function write(pitch, yaw, roll)
                return native(entry.world, address, path, pitch, yaw, roll)
            end
            local function compare(pitch, yaw, roll)
                stock(pitch, yaw, roll)
                local expected = pivot:K2_GetComponentRotation()
                stock(0, 0, 0)
                assert(write(pitch, yaw, roll), "remote head setter lost its scope")
                local actual = pivot:K2_GetComponentRotation()
                for _, axis in ipairs({"Pitch", "Yaw", "Roll"}) do
                    assert(math.abs((actual[axis] - expected[axis] + 180) % 360 - 180) < .01,
                        "remote head rotation diverged on " .. axis)
                end
            end
            local function measure(setter)
                local heap, started = collectgarbage("count"), stamp()
                for _ = 1, 16 do
                    setter(25, 179, 12)
                    setter(-30, -177, -16)
                end
                return (stamp() - started) / 1000, collectgarbage("count") - heap
            end
            if path and write(original.Pitch, original.Yaw, original.Roll) then
                local running = collectgarbage("isrunning")
                local ok, result = pcall(function()
                    assert(not native(0, address, path, 0, 0, 0), "accepted an invalid head world")
                    assert(not native(entry.world, 0, path, 0, 0, 0), "accepted an invalid head owner")
                    assert(not native(entry.world, address, path .. "_missing", 0, 0, 0),
                        "accepted a missing head pivot")
                    compare(25, 179, 12)
                    compare(-30, -177, -16)
                    compare(4, 60, 0)
                    collectgarbage("stop")
                    local native_ms, native_kib = measure(write)
                    local lua_ms, lua_kib = measure(stock)
                    return ("%.3f,%.3f,%.3f,%.3f"):format(native_ms, lua_ms, native_kib, lua_kib)
                end)
                if running then collectgarbage("restart") end
                stock(original.Pitch, original.Yaw, original.Roll)
                assert(ok, result)
                return result
            end
        end
    end
    return "unavailable"
end

return avatar
""")
    return source.replace("\nreturn avatar\n", "\n" + fixture, 1)


def instrument_switch_reads(source):
    read = "    local encoded = read_switch(entry, name, state, phase, row, native_world_address)\n"
    census = "    local discovered = census(state, phase)\n"
    if source.count(read) != 1 or source.count(census) != 1:
        raise ValueError("The stock switch timing anchors changed")
    source = source.replace(read, """    local category = entry.latch and "switches.latch" or entry.candle and "switches.candle"
        or entry.power and "switches.powered_prop" or "switches.linked"
    local encoded = SilverfishProfileCrossroadsCall(category, read_switch, entry, name, state, phase, row,
        native_world_address)
""").replace(census, '    local discovered = SilverfishProfileCrossroadsCall("switches.census", census, state, phase)\n')
    if "local function latch_row(" not in source:
        return source
    end = "\nreturn switches\n"
    assert source.count(end) == 1
    return source.replace(end, """
function SilverfishProfileStockLatchRows(state, phase, row)
    if not state.map:match("/CrossRoads_P$") then return end
    local native = SilverfishReadNativeDoorLatch
    assert(type(native) == "function", "missing native cached latch reader")
    local world = state.world:GetAddress()
    local function read(entry, known)
        if known then
            return native(world, entry.address, entry.path, entry.door_address, entry.lever_address, known)
        end
        return native(world, entry.address, entry.path, entry.door_address, entry.lever_address)
    end
    local live = {}
    for name, entry in pairs(census(state, phase)) do
        if entry.latch and entry.address and type(read(entry)) == "boolean" then
            live[#live + 1] = {name = name, entry = entry}
        end
    end
    assert(#live > 0, "no qualified Crossroads latch entries for status comparison")
    local function previous(name, entry)
        local locked, pitch, yaw, roll, door = read(entry)
        return row("native-stock-switch", state.map, name, bit(locked), pitch, yaw, roll, "-", "-", "door=" .. door)
    end
    local encoded = 0
    local function count_rows(...)
        encoded = encoded + 1
        return row(...)
    end
    for _, sample in ipairs(live) do
        local name, entry = sample.name, sample.entry
        local locked, pitch, yaw, roll, door = read(entry)
        assert(type(locked) == "boolean" and type(door) == "string", "missing verified stock latch")
        local current, p, y, r, repeated = read(entry, door)
        assert(current == locked and p == pitch and y == yaw and r == roll and repeated == nil,
            "warm latch did not preserve the current stock fields and omit the unchanged name")
        local stale, sp, sy, sr, refreshed = read(entry, door .. "_missing")
        assert(stale == locked and sp == pitch and sy == yaw and sr == roll and refreshed == door,
            "latch did not refresh a stale cached door name")
        assert(native(world + 1, entry.address, entry.path, entry.door_address, entry.lever_address, door) == nil,
            "warm latch accepted another world")
        local expected = previous(name, entry)
        assert(read_switch(entry, name, state, phase, count_rows, world) == expected, "cached latch bytes differ")
        local encoded_on_first = encoded
        assert(read_switch(entry, name, state, phase, count_rows, world) == expected and encoded == encoded_on_first,
            "unchanged latch row was re-encoded")
        assert(read_switch(entry, name, state, phase, row, world) == expected, "stock formatter latch bytes differ")
    end
    local count = 64
    local function current()
        for _, sample in ipairs(live) do read_switch(sample.entry, sample.name, state, phase, row, world) end
    end
    local function prior()
        for _, sample in ipairs(live) do previous(sample.name, sample.entry) end
    end
    local native_ms, previous_ms, native_kib, previous_kib = SilverfishProfileCrossroadsCompare(count, current, prior)
    return ("%d,%d,%.3f,%.3f,%.3f,%.3f"):format(#live, count, native_ms, previous_ms, native_kib, previous_kib)
end

return switches
""", 1)


def instrument_anomaly_work(source):
    calls = (
        "pyrogeist.apply", "shadows.project", "lamps.project", "observers.target", "observers.publish_rewards",
        "effects.observe_spatial_cues", "canisters.rows", "drum_fire.rows", "fixed.rows", "destructibles.rows", "acid_pools.rows",
        "electrodes.observe",
    )
    start, separator, rest = source.partition("function fields.rows(")
    if not separator:
        raise ValueError("The anomaly status timing anchor changed")
    for call in calls:
        anchor = call + "("
        if rest.count(anchor) != 1:
            raise ValueError(f"The anomaly status call changed: {call}")
        rest = rest.replace(anchor, f'SilverfishProfileCrossroadsCall("anomalies.{call}", {call}, ')
    return start + separator + rest.replace("\nreturn fields\n", """
function SilverfishProfileAnomalySamples()
    local native, stamp = SilverfishReadNativeAnomalySample, SilverfishBridgeProfileStamp
    if type(native) ~= "function" or not valid(world) then return "unavailable" end
    local address, tracked = world:GetAddress(), {}
    for key, entry in pairs(active) do
        local x, y, z, collision = native(key, address)
        if x ~= nil then
            local lx, ly, lz, lc = sample_anomaly(entry.actor, entry.kind, key, address, nil)
            assert(x == lx and y == ly and z == lz and collision == lc, "anomaly sample diverged from reflection")
            assert(native(key, address + 1) == nil and native(0, address) == nil, "unqualified anomaly sample")
            tracked[#tracked + 1] = {key = key, actor = entry.actor, kind = entry.kind}
        end
    end
    if #tracked == 0 then return "unavailable" end
    local function measure(reader)
        local heap, started = collectgarbage("count"), stamp()
        for _ = 1, 32 do
            for _, entry in ipairs(tracked) do
                sample_anomaly(entry.actor, entry.kind, entry.key, address, reader)
            end
        end
        return (stamp() - started) / 1000, collectgarbage("count") - heap
    end
    local running = collectgarbage("isrunning")
    collectgarbage("stop")
    local ok, answer = pcall(function()
        local native_ms, native_kib = measure(native)
        local lua_ms, lua_kib = measure(nil)
        return ("%d,%.3f,%.3f,%.3f,%.3f"):format(#tracked, native_ms, lua_ms, native_kib, lua_kib)
    end)
    if running then collectgarbage("restart") end
    assert(ok, answer)
    return answer
end

function SilverfishProfileElectrodeSamples()
    local native, stamp = SilverfishReadNativeElectrodeSample, SilverfishBridgeProfileStamp
    if type(native) ~= "function" or not valid(world) then return "unavailable" end
    local address, tracked = world:GetAddress(), {}
    local function stock(actor)
        local sparks, loop = actor.NI_Sparks, actor.SparkLoop_Cue
        local sparks_owner, loop_owner = sparks:GetOwner(), loop:GetOwner()
        assert(sparks_owner:GetAddress() == actor:GetAddress() and loop_owner:GetAddress() == actor:GetAddress())
        local center = actor.Sphere:K2_GetComponentLocation()
        return actor.Triggered, sparks:IsActive(), center.X, center.Y, center.Z
    end
    for key, entry in pairs(active) do
        if entry.kind == "electrode" and valid(entry.actor) then
            local expected = table.pack(stock(entry.actor))
            local actual = table.pack(native(key, address))
            assert(actual.n == 5, "a tracked stock Electrode fell back to Lua: " .. tostring(key))
            for index = 1, 5 do assert(actual[index] == expected[index], "Electrode sample diverged at " .. index) end
            assert(native(key, address + 1) == nil and native(0, address) == nil, "unqualified Electrode sample")
            tracked[#tracked + 1] = {key = key, actor = entry.actor}
        end
    end
    if #tracked == 0 then return "unavailable" end
    local function measure(read)
        local heap, started = collectgarbage("count"), stamp()
        for _ = 1, 32 do for _, entry in ipairs(tracked) do read(entry) end end
        return (stamp() - started) / 1000, collectgarbage("count") - heap
    end
    local running = collectgarbage("isrunning")
    collectgarbage("stop")
    local ok, result = pcall(function()
        local native_ms, native_kib = measure(function(entry) return native(entry.key, address) end)
        local lua_ms, lua_kib = measure(function(entry) return stock(entry.actor) end)
        return ("%d,%.3f,%.3f,%.3f,%.3f"):format(#tracked, native_ms, lua_ms, native_kib, lua_kib)
    end)
    if running then collectgarbage("restart") end
    assert(ok, result)
    return result
end

return fields
""", 1)


def instrument_vital_reads(source):
    anchor = "function scope.vitals_for_status(details, save)\n"
    if source.count(anchor) != 1:
        raise ValueError("The vitals timing anchor changed")
    fixture = """local vital_details, vital_save
function SilverfishProfileCrossroadsVitals()
    local details, save = vital_details, vital_save
    local function from_lua()
        local fatigue, intox, sickness = scope.personal_flags(save)
        return save.PlayerHealth, save.PlayerFood, save.PlayerRegen, save.PlayerStim,
            fatigue, intox, sickness, save.PlayerRads
    end
    local native = table.pack(scope.vitals_for_status(details, save))
    local stock = table.pack(from_lua())
    for index = 1, 8 do assert(native[index] == stock[index], "native vital read differs at field " .. index) end
    local name, pawn_address, save_address = details.name, details.pawn:GetAddress(), save:GetAddress()
    assert(type(SilverfishReadBoundNativeVitals(name, pawn_address, save_address)) == "number", "native vitals unavailable")
    assert(SilverfishReadBoundNativeVitals(name, pawn_address, save_address + 1) == nil, "mismatched save read accepted")
    assert(SilverfishReadBoundNativeVitals(name, pawn_address + 1, save_address) == nil, "mismatched pawn read accepted")
    local rounds = 512
    local function measure(fn, ...)
        local before = os.clock()
        for index = 1, rounds do fn(...) end
        return (os.clock() - before) * 1000
    end
    local native_first = measure(scope.vitals_for_status, details, save)
    local lua_first = measure(from_lua)
    local lua_second = measure(from_lua)
    local native_second = measure(scope.vitals_for_status, details, save)
    return ("%d,%.3f,%.3f"):format(rounds * 2, native_first + native_second, lua_first + lua_second)
end

"""
    wrapped = source.replace(anchor, fixture + anchor + "    vital_details, vital_save = details, save\n")
    baseline = "SilverfishReadBoundNativeVitals(details.name, details.pawn:GetAddress(), save:GetAddress())"
    if wrapped.count(baseline) != 1:
        raise ValueError("The native vitals call changed")
    return wrapped.replace(baseline, 'SilverfishProfileCrossroadsCall("vitals.native", SilverfishReadBoundNativeVitals, '
                           'details.name, details.pawn:GetAddress(), save:GetAddress())')


def instrument_guest_status_binding(source):
    if "function guest_save.status_context(" not in source:
        return source
    sync = "function guest_save.sync(state, phase)\n"
    checked = "    if not changed then state.status_guest_saves, state.status_guest_lease = verified, fresh end\n"
    end = "\nreturn guest_save\n"
    assert source.count(sync) == source.count(checked) == source.count(end) == 1
    probe = """
function SilverfishProfileCrossroadsGuestBinding()
    local state = assert(guest_status_observation, "missing observed guest status")
    local detail = assert(state.guests[1], "missing guest pawn")
    local pawn, save, character = guest_save.status_context(state, "hosting", detail, true)
    local expected_pawn, expected_save, expected_character = guest_save.exact_item_context(state, "hosting", detail.name)
    assert(same(pawn, expected_pawn) and same(save, expected_save) and character == expected_character)
    local observed_context = guest_save.observed_item_context or function(state, phase, detail)
        return guest_save.status_context(state, phase, detail, true)
    end
    if guest_save.observed_item_context then
        local observed_pawn, observed_save, observed_character = observed_context(state, "hosting", detail)
        assert(same(pawn, observed_pawn) and same(save, observed_save) and character == observed_character)
        local cached = state.status_guest_saves
        state.status_guest_saves = nil
        local fallback_pawn, fallback_save, fallback_character = observed_context(state, "hosting", detail)
        assert(same(pawn, fallback_pawn) and same(save, fallback_save) and character == fallback_character)
        assert(not observed_context(state, "hosting", {name=detail.name, pawn=state.local_pawn.pawn}))
        state.status_guest_saves = cached
    end
    assert(not guest_save.status_context(state, "connected", detail, true))
    assert(not guest_save.status_context(state, "hosting", {name=detail.name, pawn=state.local_pawn.pawn}, true))
    assert(not guest_save.status_context({world=state.world, map="other", status_guest_saves=state.status_guest_saves,
        status_guest_lease=true}, "hosting", detail, true))
    local rounds = 128
    local function measure(fn, ...)
        local start = os.clock()
        for _ = 1, rounds do fn(...) end
        return 1000 * (os.clock() - start)
    end
    local reused = measure(observed_context, state, "hosting", detail)
    local exact = measure(guest_save.exact_item_context, state, "hosting", detail.name)
    exact = exact + measure(guest_save.exact_item_context, state, "hosting", detail.name)
    reused = reused + measure(observed_context, state, "hosting", detail)
    local summary = ("%d,%.3f,%.3f"):format(rounds * 2, exact, reused)
    local native = SilverfishCertifyNativeDetachedSave
    if type(native) ~= "function" then return summary end
    local binding = assert(bindings[detail.name], "missing stable detached guest binding")
    local host = assert(state.local_pawn, "missing host pawn")
    assert(native_matches(binding) == true, "the native detached binding fell back to Lua")
    local function certify(detached, world)
        return native(binding.name, binding.controller_name, binding.connection_name, binding.pawn:GetAddress(),
            detached, binding.stock:GetAddress(), world, binding.owner:GetAddress(), binding.host:GetAddress(),
            binding.host_controller:GetAddress(), binding.controller:GetAddress(), binding.driver:GetAddress(),
            binding.connection:GetAddress())
    end
    local detached, world = binding.detached:GetAddress(), binding.world:GetAddress()
    assert(certify(detached, world) == true and certify(detached, world + 1) == nil
        and certify(binding.stock:GetAddress(), world) == nil, "detached reader accepted a stale world or shared save")
    local stale_guest = {pawn = host.pawn, controller_object = detail.controller_object}
    assert(not verified_binding(binding, state, host, stale_guest, false)
        and not verified_binding(binding, state, host, stale_guest, true), "stale guest pawn retained a binding")

    local function observe(allow_native)
        return verified_binding(binding, state, host, detail, allow_native)
    end
    assert(observe(false) and observe(true), "Lua and native stable binding observations differ")
    local function measure_binding(allow_native)
        local heap, started = collectgarbage("count"), SilverfishBridgeProfileStamp()
        for _ = 1, 32 do observe(allow_native) end
        return (SilverfishBridgeProfileStamp() - started) / 1000, collectgarbage("count") - heap
    end
    local running = collectgarbage("isrunning")
    collectgarbage("stop")
    local ok, result = pcall(function()
        local native_first, native_first_heap = measure_binding(true)
        local lua_first, lua_first_heap = measure_binding(false)
        local lua_second, lua_second_heap = measure_binding(false)
        local native_second, native_second_heap = measure_binding(true)
        return ("%d,%.3f,%.3f,%.3f,%.3f"):format(64, native_first + native_second, lua_first + lua_second,
            native_first_heap + native_second_heap, lua_first_heap + lua_second_heap)
    end)
    if running then collectgarbage("restart") end
    if not ok then error(result, 0) end
    return summary .. ";" .. result
end
"""
    return source.replace(sync, "local guest_status_observation\n\n" + sync).replace(checked, checked +
        "    if state.status_guest_lease then guest_status_observation = state end\n").replace(end, probe + end)


def read_comparison(raw):
    raw, memory, sizes, commands, intervals, engine_tick = raw.split("|")
    raw, status = raw.split("^")
    summary, slow_frame = raw.split("!")
    duration, *sections = summary.split(";")
    totals = {}
    for section in sections:
        name, count, p50, p95, p99, maximum, total, *cycles = section.split(",")
        cpu = dict(zip(("p50", "p95", "p99", "max", "sum"), map(int, cycles), strict=True))
        totals[name] = dict(count=int(count), p50_ms=float(p50), p95_ms=float(p95), p99_ms=float(p99),
                            max_ms=float(maximum), sum_ms=float(total), thread_cycles=cpu)
        assert all(value >= 0 for value in cpu.values()), (name, cpu)
    assert float(duration) >= 3 and totals["frame"]["count"] > 10
    peak, *calls = slow_frame.split(";")
    elapsed, peak_cycles, peak_heap_delta = peak.split(",")
    slow_calls, call_cycles = {}, {}
    for entry in calls:
        name, wall, cycles = entry.split(",")
        slow_calls[name], call_cycles[name] = float(wall), int(cycles)
    frame_size, *stages = status.split(";")
    (max_rows, max_bytes, heap_start, heap_peak, max_drop, large_drops,
     old_pause, old_step, pause, step, skipped_observers, skipped_status, *collector) = frame_size.split(",")
    skipped_observers, skipped_status = int(skipped_observers), int(skipped_status)
    assert ("delayed_observers" not in totals) is (skipped_observers > 0)
    if not skipped_status:
        assert totals["write_status"]["count"] > 3
    heap = {"start_kib": float(heap_start), "peak_kib": float(heap_peak),
            "largest_drop_kib": float(max_drop), "drops_over_one_mib": int(large_drops)}
    if int(old_pause):
        heap["gc_settings"] = {"previous_pause": int(old_pause), "previous_step_multiplier": int(old_step),
                               "sampled_pause": int(pause), "sampled_step_multiplier": int(step)}
    if collector:
        started, running, stopped, restored, limit = map(int, collector)
        assert all(value in (0, 1) for value in (started, restored, limit))
        assert running >= 0 and stopped >= 0 and running + stopped == totals["frame"]["count"] + 1
        heap["automatic_collection"] = {"running_at_start": bool(started), "running_samples": running,
                                        "stopped_samples": stopped, "running_after_restore": bool(restored),
                                        "heap_growth_limit_reached": bool(limit)}
    status_peaks = {}
    for entry in stages:
        name, wall, cycles, heap_delta = entry.split(",")
        status_peaks[name] = {"elapsed_ms": float(wall), "thread_cycles": int(cycles),
                              "lua_heap_delta_kib": float(heap_delta)}
    if not skipped_status:
        assert int(max_bytes) > 0 and int(max_rows) > 0 and "status_native_publish" in status_peaks, status
    heap_calls = {}
    for entry in memory.split(";")[1:]:
        name, count, drops, growth, peak_growth = entry.split(",")
        heap_calls[name] = {"nonnegative_samples": int(count), "heap_drops": int(drops),
                            "inclusive_growth_kib": float(growth), "peak_inclusive_growth_kib": float(peak_growth)}
    status_bytes_by_tag = {entry.split(",")[0]: int(entry.split(",")[1]) for entry in sizes.split(";")[1:]}
    if not skipped_status:
        assert status_bytes_by_tag and sum(status_bytes_by_tag.values()) <= int(max_bytes)
    tick_sources = {}
    for entry in commands.split(";")[1:]:
        name, ticks, snapshots = entry.split(",")
        tick_sources[name] = {"ticks": int(ticks), "snapshot_attempts": int(snapshots)}
    if skipped_status:
        assert "due/scheduled" not in tick_sources
    else:
        assert tick_sources
    slow_intervals = []
    for entry in intervals.split(";")[1:]:
        elapsed_ms, cycles, heap_delta, tick, observers, status = entry.split(",")
        slow_intervals.append({"elapsed_ms": float(elapsed_ms), "thread_cycles": int(cycles),
                               "lua_heap_delta_kib": float(heap_delta), "tick_ms": float(tick),
                               "delayed_observers_ms": float(observers), "status_in_tick_ms": float(status)})
    assert len(slow_intervals) == min(5, totals.get("frame_over_16ms", {}).get("count", 0))
    assert not slow_intervals or slow_intervals[0]["elapsed_ms"] == float(elapsed)
    native_interval = {}
    if engine_tick:
        header, *phase_rows = engine_tick.split(";")
        fields = [int(value) for value in header.split(",")]
        viewport, fields = fields[11:], fields[:11]
        count, longest = fields[:2]
        assert count > 10, engine_tick
        native_interval = {"engine_tick_intervals": count, "max_interval_ms": longest / 1000}
        if len(fields) == 5:
            engine, cycles, engine_cycles = fields[2:]
            assert 0 <= engine <= longest and 0 <= engine_cycles <= cycles, engine_tick
            native_interval.update(engine_tick_ms_in_max_interval=engine / 1000,
                                   interval_thread_cycles=cycles, engine_tick_cycles_in_max_interval=engine_cycles)
        else:
            pre, engine, between, cycles, pre_cycles, engine_cycles, between_cycles, inside, outside = fields[2:]
            assert min(fields) >= 0 and pre + engine + between == longest, engine_tick
            assert pre_cycles + engine_cycles + between_cycles == cycles, engine_tick
            native_interval.update(pre_tick_ms_in_max_interval=pre / 1000,
                                   engine_tick_ms_in_max_interval=engine / 1000,
                                   between_ticks_ms_in_max_interval=between / 1000, interval_thread_cycles=cycles,
                                   pre_tick_cycles_in_max_interval=pre_cycles,
                                   engine_tick_cycles_in_max_interval=engine_cycles,
                                   between_ticks_cycles_in_max_interval=between_cycles,
                                   lua_scheduler_inside_pre_bracket=inside, lua_scheduler_outside_pre_bracket=outside)
            if viewport:
                covered, unpaired, viewport_outside = viewport
                assert min(viewport) >= 0 and covered + unpaired <= count, engine_tick
                peaks = {}
                for phase, row in zip(("interval", "pre_tick", "engine_tick"), phase_rows, strict=True):
                    (sequence, wall, pre_wall, engine_wall, between_wall, cpu, pre_cpu, engine_cpu, between_cpu,
                     calls, viewport_wall, viewport_cpu) = map(int, row.split(","))
                    assert 1 <= sequence <= count and 0 <= pre_wall <= wall <= longest, engine_tick
                    assert min(engine_wall, between_wall, pre_cpu, engine_cpu, between_cpu) >= 0, engine_tick
                    assert pre_wall + engine_wall + between_wall == wall, engine_tick
                    assert pre_cpu + engine_cpu + between_cpu == cpu, engine_tick
                    assert calls >= -1 and 0 <= viewport_wall <= engine_wall, engine_tick
                    assert 0 <= viewport_cpu <= engine_cpu and (calls > 0 or viewport_wall == viewport_cpu == 0), engine_tick
                    assert calls <= 0 or covered > 0, engine_tick
                    assert calls != -1 or unpaired > 0, engine_tick
                    peaks[phase] = dict(sequence=sequence, interval_ms=wall / 1000, pre_tick_ms=pre_wall / 1000,
                                        engine_tick_ms=engine_wall / 1000, between_ticks_ms=between_wall / 1000,
                                        thread_cycles=cpu, pre_tick_cycles=pre_cpu, engine_tick_cycles=engine_cpu,
                                        between_ticks_cycles=between_cpu, viewport_tick_calls=calls)
                    if calls > 0:
                        peaks[phase].update(viewport_tick_ms=viewport_wall / 1000, viewport_tick_cycles=viewport_cpu)
                assert peaks["interval"]["interval_ms"] == longest / 1000, engine_tick
                assert peaks["pre_tick"]["pre_tick_ms"] >= peaks["interval"]["pre_tick_ms"], engine_tick
                assert peaks["engine_tick"]["engine_tick_ms"] >= peaks["interval"]["engine_tick_ms"], engine_tick
                native_interval.update(viewport_observed_intervals=covered, viewport_unpaired_intervals=unpaired,
                                       viewport_called_outside_engine_bracket=viewport_outside, phase_peaks=peaks)
            assert bool(viewport) == bool(phase_rows), engine_tick
    return {"seconds": float(duration), "timings": totals, "status_sections": status_peaks,
            "native_engine_tick": native_interval,
            "longest_intervals_over_16ms": slow_intervals, "skipped_observer_updates": skipped_observers,
            "skipped_status_checks": skipped_status,
            "max_status_bytes": int(max_bytes), "max_status_rows": int(max_rows), "lua_heap": heap,
            "heap_calls": heap_calls, "sample_status_bytes_by_tag": status_bytes_by_tag, "tick_sources": tick_sources,
            "slowest_interval": {"elapsed_ms": float(elapsed), "inclusive_calls_ms": slow_calls,
                                 "thread_cycles": int(peak_cycles), "inclusive_call_cycles": call_cycles,
                                 "lua_heap_delta_kib": float(peak_heap_delta)}}


async def capture_rendered_frame(seat, probe):
    screenshots = seat.profile / "Saved/Screenshots"
    existing = set(screenshots.rglob("*.png"))
    reply = await probe(seat.bridge, "crossroads-profile", "shot", reply_end="|end")
    assert reply == "shot|end", reply
    async with asyncio.timeout(12):
        while True:
            for path in set(screenshots.rglob("*.png")) - existing:
                with path.open("rb") as image:
                    header = image.read(24)
                if len(header) == 24 and header.startswith(b"\x89PNG\r\n\x1a\n"):
                    width, height = struct.unpack(">II", header[16:24])
                    assert width >= 320 and height >= 240, (path, width, height)
                    return {"path": str(path), "width": width, "height": height}
            await asyncio.sleep(.15)


def read_scheduler_sample(raw):
    counts, *records = raw.split(";")
    fields = ("elapsed_us", "idle_skips", "lua_invocations", "fast_takes", "fast_claims")
    sample = dict(zip(fields, map(int, counts.split(",")), strict=True))
    assert sample["elapsed_us"] > 0 and sample["idle_skips"] > 0, sample
    assert 0 <= sample["fast_claims"] <= sample["fast_takes"] <= sample["lua_invocations"], sample
    sample["fast_deferrals"] = sample["lua_invocations"] - sample["fast_claims"]
    sample["inspections"] = []
    for record in filter(None, records):
        ticket, started, lane = record.split(",")
        assert re.fullmatch(r"[0-9a-f]{32}", ticket) and lane in {"native-fast", "lua-fast", "maintenance"}, record
        sample["inspections"].append({"ticket": ticket, "claimed_us": int(started), "lane": lane})
    return sample


async def verify_bridge_scheduler_commands(host, guest, command, area):
    host_run, guest_run = host.campaign / "run", guest.client / "run"
    before, guest_before = await asyncio.gather(current_status(host_run), current_status(guest_run))
    original = before["game"]["pawns"]["guest"]
    pawn = original["name"]
    crate = full_name(area, "LootCrate_Small_BP_C_9")

    def visitor_near(point):
        return lambda state: (state.get("game", {}).get("map") == area
                              and (local := state["game"].get("pawns", {}).get("local", {}).get("location"))
                              and math.dist(local, point) < 35)

    async def measure():
        assert await command(host, "schedulerstart") == "armed"
        requests = []
        # Run through the resident guest service and authenticated host worker.
        # Seat.bridge itself is the test process's file-backed compatibility route.
        for _ in range(3):
            started = time.monotonic_ns() // 1000
            reply = await submit(guest_run, "native-loot-inspect", target=crate)
            complete = time.monotonic_ns() // 1000
            proof = reply["native_loot"]
            assert reply["ok"] and (proof["ok"], proof["pawn"], proof["crate"]) == (True, pawn, crate), reply
            assert 0 < reply[native_loot.INSPECTION_BYTES] < 2048, reply
            requests.append((started, complete, reply[native_loot.INSPECTION_BYTES]))
        ordinary = await submit(host_run, "native-inventory-list")
        assert ordinary["ok"] and ordinary["native_inventory"]["owner"] == "host", ordinary
        sample = read_scheduler_sample(await command(host, "schedulerread"))
        claims = sample["inspections"]
        assert len(claims) == len(requests) and len(set(row["ticket"] for row in claims)) == len(claims), sample
        assert any(row["lane"] == "native-fast" for row in claims), sample
        for claim, (started, complete, reply_bytes) in zip(claims, requests, strict=True):
            assert started <= claim["claimed_us"] <= complete, (claim, started, complete)
            claim.update(request_to_claim_ms=(claim["claimed_us"] - started) / 1000,
                         request_to_reply_ms=(complete - started) / 1000, compact_host_reply_bytes=reply_bytes)
        sample["ordinary_inventory_request_completed"] = True
        return sample

    approached = await host.bridge.command("native-loot-approach", pawn, crate, timeout=5)
    location, = (row["location"] for row in approached["pawns"].values() if row["name"] == pawn)
    try:
        await wait_resident_status(guest_run, visitor_near(location))
        normal = await measure()
        try:
            assert await asyncio.gather(command(host, "lowfps"), command(guest, "lowfps")) == ["lowfps", "lowfps"]
            capped = await measure()
        finally:
            assert await asyncio.gather(command(host, "uncap"), command(guest, "uncap")) == ["uncap", "uncap"]
    finally:
        restored = await host.bridge.restore("guest", {"location": original["location"]})
        expected = restored["pawns"]["guest"]["location"]
        await wait_resident_status(guest_run, visitor_near(expected))
    for run, initial in ((host_run, before), (guest_run, guest_before)):
        final = await wait_resident_status(run, lambda state: state["game"]["sequence"] > initial["game"]["sequence"])
        assert (final["state"], final["generation"], final["zone_epoch"], final["game"]["map"]) == (
            initial["state"], initial["generation"], initial["zone_epoch"], area), final
        assert final["game"]["pawns"]["local"]["name"] == initial["game"]["pawns"]["local"]["name"], final
        assert final.get("local_bridge") == final.get("local_status_source") == "memory"
    return {"uncapped": normal, "capped_at_10_fps": capped, "session_and_pawns_preserved": True,
            "status_sequence_advanced": True}


async def profile_world(host, guest, area, probe, *, gc_trial=False, host_maintenance_trial=False):
    guest_run = guest.client / "run"
    seats = {"host": host, "guest": guest}
    runs = {"host": host.campaign / "run", "guest": guest_run}
    counters = ("quic_datagrams_sent", "quic_datagrams_received", "quic_payload_bytes_sent", "quic_payload_bytes_received",
                "game_packets_queued", "game_packets_delivered", "game_packets_compressed",
                "game_payload_bytes_queued", "game_wire_payload_bytes_queued", "game_wire_payload_bytes_received",
                "game_payload_bytes_delivered", "loot_motion_datagrams_queued", "loot_motion_datagrams_received",
                "loot_motion_bytes_queued", "loot_motion_bytes_received",
                "keepalive_probes_queued", "keepalive_probes_acked", "keepalive_ticks_congested",
                "relay_queue_evicted_frames", "relay_queue_expired_frames", "interaction_priority_passes",
                "snapshot_responses_encoded", "snapshot_delta_responses", "snapshot_unchanged_responses",
                "snapshot_row_delta_responses", "snapshot_world_delta_responses", "snapshot_rows_changed",
                "snapshot_encoded_bytes", "snapshot_plaintext_bytes", "snapshot_responses_decoded", "snapshot_received_bytes")

    async def transport():
        async def sample(run):
            frame = await current_status(run)
            # The worker snapshots these counters before serving the diagnostic request.
            return frame.get("transport", {}), frame["updated_unix"]

        return dict(zip(runs, await asyncio.gather(*(sample(run) for run in runs.values())), strict=True))

    async with asyncio.timeout(8):
        while True:
            game = (await current_status(runs["host"])).get("game", {})
            pawn_rates = game.get("native_replication_rates", {})
            if game.get("map") == area and len(pawn_rates) >= 2:
                break
            await asyncio.sleep(.1)
    assert all(0 < entry["cap_hz"] <= 20 for entry in pawn_rates.values()), pawn_rates

    def traffic(before, after):
        measurements = {}
        for seat in runs:
            first, started = before[seat]
            last, finished = after[seat]
            assert finished > started, (seat, "transport samples did not advance", started, finished)
            measurements[seat] = {key: last[key] - first[key] for key in counters
                                  if key in first and key in last and first[key] <= last[key]}
            measurements[seat].update(sample_seconds=round(finished - started, 6),
                                      keepalive_rtt_us=last.get("keepalive_rtt_us"),
                                      relay_queue_wait_max_ns=last.get("relay_queue_wait_max_ns"))
        return measurements

    async def command(seat, action):
        response = await probe(seat.bridge, "crossroads-profile", action, reply_end="|end")
        return response.removesuffix("|end")

    async def gait_counts():
        return tuple(map(int, (await command(host, "avatargaitcounts")).split(",")))

    async def arm(action="arm"):
        assert await asyncio.gather(*(command(seat, action) for seat in seats.values())) == ["armed", "armed"]

    async def read(seat):
        async with asyncio.timeout(7):
            while (raw := await command(seat, "read")) == "sampling":
                await asyncio.sleep(.16)
        return read_comparison(raw)

    async def collect():
        profiles = await asyncio.gather(*(read(seat) for seat in seats.values()))
        for seat, profile in zip(seats, profiles, strict=True):
            timings = profile["timings"]
            if session_census:
                assert timings.get("status_native_session_publish", {}).get("count", 0) > 0, (seat, area, timings)
            for operation in ("command_mailbox", "crate_inline_scan", "journal_host_context",
                              "death_pawn_receipt", "roster_spawn_qualify",
                              "player_actor_fallback", "stash_ui_binding"):
                assert operation not in timings, (operation, timings.get(operation))
            discoveries = timings["loose_discovery"]["count"]
            assert 0 < discoveries <= math.ceil(profile["seconds"] / .125) + 1, profile
            lookups = timings.get("player_actor_query", {}).get("count", 0)
            if seat == "guest":
                assert (session_census or lookups > 0) and lookups <= math.ceil(profile["seconds"]) + 1, (
                    area, lookups, profile["seconds"])
                weather_reads = timings.get("weather_status_readback", {}).get("count", 0)
                assert weather_reads <= math.ceil(profile["seconds"] / .5) + 1, (area, weather_reads)
            else:
                assert lookups == 0, (area, lookups)
                drop_checks = timings.get("host_drop_context", {}).get("count", 0)
                drop_reuses = timings.get("host_drop_reused", {}).get("count", 0)
                assert 0 < drop_checks + drop_reuses <= timings["write_status"]["count"], (area, drop_checks, drop_reuses)
        return dict(zip(seats, profiles, strict=True))

    async def compare_vitals(seat):
        calls, native_ms, lua_ms = map(float, (await command(seat, "vitals")).split(","))
        return {"reads_per_path": int(calls), "native_ms": native_ms, "lua_ms": lua_ms,
                "all_vitals_matched": True, "wrong_pawn_and_save_refused": True}

    async def compare_rows(seat):
        calls, native_ms, lua_ms, native_cycles, lua_cycles = (await command(seat, "rows")).split(",")
        return {"rows_per_path": int(calls), "native_ms": float(native_ms), "lua_ms": float(lua_ms),
                "native_cycles": int(native_cycles), "lua_cycles": int(lua_cycles), "all_rows_matched": True}

    async def compare_status_reuse(seat):
        reply = await command(seat, "rowreuse")
        if reply == "unavailable":
            return None
        assert not reply.startswith("status row reuse comparison failed"), reply
        rows, passes, cached_ms, uncached_ms, cached_kib, uncached_kib = map(float, reply.split(","))
        assert rows > 0 and passes > 0 and cached_kib < uncached_kib, reply
        return {"sample_rows": int(rows), "passes_per_formatter": int(passes), "all_rows_matched": True,
                "cached_ms": cached_ms, "uncached_ms": uncached_ms,
                "cached_heap_growth_kib": cached_kib, "uncached_heap_growth_kib": uncached_kib}

    async def compare_status_numbers(seat):
        reply = await command(seat, "rownumbers")
        if reply == "unavailable":
            return None
        assert not reply.startswith("status number comparison failed"), reply
        rows, native_ms, baseline_ms, native_kib, baseline_kib = map(float, reply.split(","))
        assert rows == 130 and native_kib < baseline_kib, reply
        return {"sample_rows": int(rows), "native_ms": native_ms, "baseline_ms": baseline_ms,
                "native_heap_growth_kib": native_kib, "baseline_heap_growth_kib": baseline_kib,
                "all_rows_matched": True}

    async def compare_switch_reads(seat):
        reply = await command(seat, "switchreader")
        if reply == "unavailable":
            return None
        assert not reply.startswith("switch comparison failed"), reply
        stock, _, cached_latch = reply.partition(";")
        (switches, streamed, native_ms, lua_ms, native_kib, lua_kib, candle_reads, candle_ms, candle_kib,
         latch_reads, latch_ms, latch_kib) = map(float, stock.split(","))
        result = {"fast_reads_per_pass": int(switches), "streamed_fast_reads_per_pass": int(streamed),
                "passes_per_reader": 32, "all_rows_matched": True,
                "native_ms": native_ms, "lua_ms": lua_ms, "native_heap_growth_kib": native_kib,
                "lua_heap_growth_kib": lua_kib, "native_candle_reads_per_pass": int(candle_reads),
                "without_native_candle_ms": candle_ms, "without_native_candle_heap_growth_kib": candle_kib,
                "native_latch_reads_per_pass": int(latch_reads), "without_native_latch_ms": latch_ms,
                "without_native_latch_heap_growth_kib": latch_kib}
        if cached_latch:
            actors, count, cached_ms, prior_ms, cached_kib, prior_kib = map(float, cached_latch.split(","))
            result["cached_latch_row"] = {"latches": int(actors), "passes_per_path": int(count),
                                          "cached_ms": cached_ms, "previous_ms": prior_ms,
                                          "cached_heap_growth_kib": cached_kib, "previous_heap_growth_kib": prior_kib,
                                          "all_rows_matched": True, "unchanged_row_reused": True,
                                          "stale_name_refreshed": True, "invalid_world_refused": True}
        return result

    def position(status):
        return status.get("game", {}).get("pawns", {}).get("local", {}).get("location")

    def pawns_here(frame):
        game = frame.get("game", {})
        pawns = game.get("pawns", {})
        return (game.get("map") == area and set(pawns) == {"local", "guest"}
                and all(row.get("name", "").startswith(f"Player_FP_C {area}.") and row.get("location")
                        for row in pawns.values())
                and pawns["local"]["name"] != pawns["guest"]["name"])

    baseline = await wait_resident_status(guest_run, pawns_here)
    wall_status = await asyncio.gather(*(wait_resident_status(
        run, lambda frame: frame.get("game", {}).get("map") == area
        and frame["game"].get("native_zone_wall", {}).get("state") == "ready"
        and not frame["game"]["native_zone_wall"]["failure"]) for run in runs.values()))
    object_paths = await asyncio.gather(*(command(seat, "objectpath") for seat in seats.values()))
    verified_lookup = "matched world and package, returned an invalid object for the missing path"
    assert all(result in ("unavailable", verified_lookup) for result in object_paths), object_paths
    bridge_lifecycle = await read_native_bridge_lifecycle(host, guest, probe, expected="attached")
    collector_modes = await read_collector_modes(host, guest, probe)
    session_census = await read_session_census(host, guest, probe, area)
    world_scene = await read_world_scene(command, host)
    native_host_weather = await read_host_weather_observation(host, probe, area)
    pause_scope = await read_pause_scope(command, seats) if area == CROSSROADS else {}
    if area == CROSSROADS and session_census:
        assert all(sample["prior_travel_map_refused"] for sample in session_census.values()), session_census
    scheduler = {}

    async def start_scheduler_sample():
        states = await asyncio.gather(*(command(seat, "schedulerstart") for seat in seats.values()))
        assert states in (["armed", "armed"], ["legacy", "legacy"]), states
        return states[0] == "armed"

    async def idle_scheduler_sample(frame_profile):
        measurements = await asyncio.gather(*(command(seat, "schedulerread") for seat in seats.values()))
        samples = dict(zip(seats, map(read_scheduler_sample, measurements), strict=True))
        for seat, sample in samples.items():
            assert not sample["inspections"], sample
            sample["median_frame_interval_ms"] = frame_profile[seat]["timings"]["frame"]["p50_ms"]
        return samples

    scheduler_enabled = area == CROSSROADS and await start_scheduler_sample()
    before = await transport()
    await arm()
    idle = await collect()
    after_idle = await transport()
    if scheduler_enabled:
        scheduler["uncapped_idle"] = await idle_scheduler_sample(idle)
    heartbeat = {}
    if area == CROSSROADS and "keepalive_probes_queued" in after_idle["guest"][0]:
        try:
            assert await asyncio.gather(*(command(seat, "lowfps") for seat in seats.values())) == ["lowfps", "lowfps"]
            heartbeat_before = await transport()
            if scheduler_enabled:
                assert await start_scheduler_sample()
            await arm()
            low_fps = await collect()
            heartbeat_after = await transport()
            if scheduler_enabled:
                scheduler["capped_idle"] = await idle_scheduler_sample(low_fps)
        finally:
            assert await asyncio.gather(*(command(seat, "uncap") for seat in seats.values())) == ["uncap", "uncap"]
        frame_ms = {seat: profile["timings"]["frame"]["p50_ms"] for seat, profile in low_fps.items()}
        rates = traffic(heartbeat_before, heartbeat_after)
        guest_pulses = rates["guest"]
        seconds = guest_pulses["sample_seconds"]
        queued = guest_pulses["keepalive_probes_queued"]
        acked = guest_pulses["keepalive_probes_acked"]
        heartbeat = {"low_fps_heartbeat": {"seconds": seconds, "median_frame_interval_ms": frame_ms,
                                           "guest_probes_per_second": queued / seconds, "link": rates}}
        assert all(ms >= 75 for ms in frame_ms.values()), heartbeat
        assert 17 <= queued / seconds <= 23 and acked >= queued - 3, heartbeat

    async def walk(laps):
        movement = []
        # Use normal guest movement with short pulses near the stock arrival point.
        for x, y in ((1, 0), (0, 1), (-1, 0), (0, -1)) * laps:
            reply = await submit(guest_run, "walk", x=x, y=y, milliseconds=550, continuous=True)
            assert reply["ok"] and reply["movement_scheduled"], reply
            await asyncio.sleep(.58)
            point = position(await current_status(guest_run))
            if point:
                movement.append(math.dist(point, position(baseline)))
        assert movement and max(movement) >= 40, movement
        return max(movement)

    gait_before = await gait_counts() if area == CROSSROADS else ()
    before_movement = await transport()
    await arm()
    displacement = await walk(1)
    moving = await collect()
    after_movement = await transport()
    coarse = {}
    if area == CROSSROADS:
        gait_delta = tuple(after - before for before, after in zip(gait_before, await gait_counts(), strict=True))
        assert gait_delta[0] > 0, ("No native grounded gait writes during the stock walk", gait_delta)
        await arm("coarse")
        coarse_displacement = await walk(2)
        samples = await asyncio.gather(*(read(seat) for seat in seats.values()))
        assert all(sample["seconds"] >= 5 for sample in samples), samples
        coarse = {"coarse_guest_walking": dict(zip(seats, samples, strict=True)),
                  "coarse_guest_displacement_cm": coarse_displacement}
        status_reuse = await asyncio.gather(*(command(seat, "rowcacheoff") for seat in seats.values()))
        if status_reuse != ["unavailable", "unavailable"]:
            assert status_reuse == ["rowcacheoff", "rowcacheoff"], status_reuse
            try:
                await arm("coarse")
                uncached_displacement = await walk(2)
                uncached_status = await asyncio.gather(*(read(seat) for seat in seats.values()))
            finally:
                restored = await asyncio.gather(*(command(seat, "rowcacheon") for seat in seats.values()))
                assert restored == ["rowcacheon", "rowcacheon"], restored
            coarse["uncached_status_walking"] = dict(zip(seats, uncached_status, strict=True))
            coarse["uncached_status_displacement_cm"] = uncached_displacement
        baseline_world = await asyncio.gather(*(command(seat, "coarseraw") for seat in seats.values()))
        if baseline_world != ["unavailable", "unavailable"]:
            assert baseline_world == ["armed", "armed"], baseline_world
            raw_displacement = await walk(2)
            raw_samples = await asyncio.gather(*(read(seat) for seat in seats.values()))
            for sample, uncached in zip(samples, raw_samples, strict=True):
                assert uncached["seconds"] >= 5
                for readback in (sample, uncached):
                    assert readback["timings"]["observer_world_lookup"]["count"] > 20, readback
                assert sample["timings"]["observer_world_lookup"]["count"] <= sample["timings"]["delayed_observers"]["count"]
            coarse["uncached_world_walking"] = dict(zip(seats, raw_samples, strict=True))
            coarse["uncached_world_displacement_cm"] = raw_displacement
        if host_maintenance_trial:
            trials = {}
            modes = (("normal", "coarse", False, False), ("observers_suspended", "quietobservers", True, False),
                     ("status_suspended", "quietstatus", False, True), ("both_suspended", "coarsequiet", True, True))
            for repetition, order in enumerate((modes, reversed(modes)), 1):
                for label, action, observers_off, status_off in order:
                    await arm(action)
                    travelled = await walk(2)
                    samples = await asyncio.gather(*(read(seat) for seat in seats.values()))
                    assert all(sample["seconds"] >= 5 and sample["native_engine_tick"] for sample in samples), samples
                    for sample in samples:
                        ticks = sample["native_engine_tick"]
                        inside = ticks.get("lua_scheduler_inside_pre_bracket", 0)
                        outside = ticks.get("lua_scheduler_outside_pre_bracket", 0)
                        assert inside > 10 and outside <= inside * .05 + 2, ticks
                    host_sample, guest_sample = samples
                    assert not guest_sample["skipped_observer_updates"] and not guest_sample["skipped_status_checks"]
                    assert (host_sample["skipped_observer_updates"] > 0) is observers_off
                    assert (host_sample["skipped_status_checks"] > 0) is status_off
                    await wait_resident_status(guest_run, pawns_here)
                    trials[f"{label}_{repetition}"] = {"displacement_cm": travelled,
                                                      **dict(zip(seats, samples, strict=True))}
            coarse["host_maintenance_comparison"] = trials
        if gc_trial == "stopped":
            results = {}
            try:
                for label, stop_host in (("before", False), ("stopped_first", True),
                                         ("stopped_second", True), ("after", False)):
                    # Let resumed collection settle outside the timed native bracket.
                    await walk(2)
                    before_mode = await transport()
                    host_action = "gcstopped" if stop_host else "gcrunning"
                    armed = await asyncio.gather(command(host, host_action), command(guest, "gcrunning"))
                    assert armed == ["armed", "armed"], armed
                    travelled = await walk(5)
                    samples = await asyncio.gather(*(read(seat) for seat in seats.values()))
                    for seat, sample in zip(seats, samples, strict=True):
                        collection = sample["lua_heap"]["automatic_collection"]
                        assert not collection["heap_growth_limit_reached"], (seat, label, collection)
                        assert sample["seconds"] >= 12 and collection["running_at_start"], (seat, label, sample)
                        assert collection["running_after_restore"], (seat, label, collection)
                        stopped = stop_host and seat == "host"
                        assert (collection["stopped_samples"] > 0) is stopped, (seat, label, collection)
                        assert (collection["running_samples"] > 0) is not stopped, (seat, label, collection)
                        ticks = sample["native_engine_tick"]
                        inside = ticks.get("lua_scheduler_inside_pre_bracket", 0)
                        outside = ticks.get("lua_scheduler_outside_pre_bracket", 0)
                        assert inside > 10 and outside <= inside * .05 + 2, (seat, label, ticks)
                    results[label] = {"host_automatic_collection": not stop_host, "displacement_cm": travelled,
                                      **dict(zip(seats, samples, strict=True)),
                                      "transport": traffic(before_mode, await transport())}
            finally:
                restored = await command(host, "gcrestore")
                assert restored == "running", restored
            coarse["gc_stopped_comparison"] = results
        elif gc_trial == "minor":
            assert {entry["active"] for entry in collector_modes.values()} == {"generational"}, collector_modes
            results = {}
            active = None
            try:
                for label, minor in (("before", 20), ("smaller_first", 8), ("smaller_second", 8), ("after", 20)):
                    if minor != active:
                        action = "gcminorsmall" if minor == 8 else "gcminordefault"
                        applied = await asyncio.gather(*(command(seat, action) for seat in seats.values()))
                        assert applied == [f"generational,{minor},100"] * len(seats), applied
                        active = minor
                        await walk(2)
                    before_mode = await transport()
                    await arm("gcmode")
                    travelled = await walk(5)
                    samples = await asyncio.gather(*(read(seat) for seat in seats.values()))
                    assert all(sample["seconds"] >= 12 for sample in samples), samples
                    results[label] = {"minor": minor, "major": 100, "displacement_cm": travelled,
                                      **dict(zip(seats, samples, strict=True)),
                                      "transport": traffic(before_mode, await transport())}
            finally:
                await asyncio.gather(*(command(seat, "gcminordefault") for seat in seats.values()))
            coarse["gc_minor_comparison"] = results
        elif gc_trial == "generational":
            results, switches = {}, {}
            original, = {entry["active"] for entry in collector_modes.values()}
            mode = original

            async def switch(label, target):
                previous = mode
                changes = await asyncio.gather(*(command(seat, target) for seat in seats.values()))
                recorded = {}
                for seat, reply in zip(seats, changes, strict=True):
                    current, duration, before, after = reply.split(",")
                    assert current == previous, (seat, target, current, previous)
                    recorded[seat] = {"previous": current, "switch_ms": float(duration),
                                      "heap_before_kib": float(before), "heap_after_kib": float(after)}
                switches[label] = {"target": target, **recorded}

            try:
                for label, target in (("before", "incremental"), ("generational_first", "generational"),
                                      ("generational_second", "generational"), ("after", "incremental")):
                    if target != mode:
                        await switch(label, target)
                        mode = target
                        await walk(2)
                    before_mode = await transport()
                    await arm("gcmode")
                    travelled = await walk(5)
                    samples = await asyncio.gather(*(read(seat) for seat in seats.values()))
                    assert all(sample["seconds"] >= 12 for sample in samples), samples
                    results[label] = {"mode": mode, "displacement_cm": travelled,
                                      **dict(zip(seats, samples, strict=True)),
                                      "transport": traffic(before_mode, await transport())}
                assert mode == "incremental"
            finally:
                # The isolated seats may continue into further gameplay checks.
                await asyncio.gather(*(command(seat, original) for seat in seats.values()))
            coarse["gc_mode_comparison"] = {"windows": results, "switches": switches}
        elif gc_trial:
            results = {}
            original, = {entry["active"] for entry in collector_modes.values()}
            try:
                if original != "incremental":
                    await asyncio.gather(*(command(seat, "incremental") for seat in seats.values()))
                    await walk(2)
                for label, action in (("before", "gcbaseline"), ("tuned", "gctuned"), ("after", "gcbaseline")):
                    await arm(action)
                    travelled = await walk(5)
                    samples = await asyncio.gather(*(read(seat) for seat in seats.values()))
                    assert all(sample["seconds"] >= 12 for sample in samples), samples
                    if label == "tuned":
                        for sample in samples:
                            applied = sample["lua_heap"]["gc_settings"]
                            assert (applied["sampled_pause"], applied["sampled_step_multiplier"]) == (120, 160), applied
                    results[label] = {"displacement_cm": travelled, **dict(zip(seats, samples, strict=True))}
            finally:
                if original != "incremental":
                    await asyncio.gather(*(command(seat, original) for seat in seats.values()))
            coarse["gc_comparison"] = results
    settled = await wait_resident_status(guest_run, pawns_here)
    comparison = await asyncio.gather(*(compare_vitals(seat) for seat in seats.values()))
    binding = await command(host, "guestbinding")
    guest_binding = {}
    if binding != "unavailable":
        observed, _, certification = binding.partition(";")
        calls, exact, reused = map(float, observed.split(","))
        guest_binding = {"guest_binding_comparison": {"reads_per_path": int(calls),
                         "full_qualification_ms": exact, "observed_binding_ms": reused}}
        if certification:
            passes, native_ms, lua_ms, native_kib, lua_kib = map(float, certification.split(","))
            guest_binding["detached_certification_comparison"] = {
                "passes_per_path": int(passes), "native_ms": native_ms, "lua_ms": lua_ms,
                "native_heap_growth_kib": native_kib, "lua_heap_growth_kib": lua_kib,
                "all_stable_observations_matched": True, "stale_pawn_and_world_refused": True, "shared_save_refused": True,
            }
    roster = await command(host, "readyroster")
    ready_roster = {}
    if roster != "unavailable":
        assert not roster.startswith("ready roster comparison failed"), roster
        guests, passes, native_ms, lua_ms, native_kib, lua_kib = map(float, roster.split(","))
        ready_roster = {"ready_roster_comparison": {"guests": int(guests), "passes_per_path": int(passes),
                        "native_ms": native_ms, "lua_ms": lua_ms, "native_heap_growth_kib": native_kib,
                        "lua_heap_growth_kib": lua_kib, "all_observations_matched": True}}
    rows = await asyncio.gather(*(compare_rows(seat) for seat in seats.values()))
    reused_rows = await asyncio.gather(*(compare_status_reuse(seat) for seat in seats.values()))
    numeric_rows = await asyncio.gather(*(compare_status_numbers(seat) for seat in seats.values()))
    switches = await asyncio.gather(*(compare_switch_reads(seat) for seat in seats.values()))
    exit_result = await command(host, "exitposition")
    exit_position = None
    if exit_result != "unavailable":
        assert not exit_result.startswith("exit position comparison failed"), exit_result
        reads, native_ms, lua_ms, native_kib, lua_kib = map(float, exit_result.split(","))
        exit_position = {"reads_per_reader": int(reads), "all_positions_matched": True,
                         "wrong_scope_refused": True, "native_ms": native_ms, "lua_ms": lua_ms,
                         "native_heap_growth_kib": native_kib, "lua_heap_growth_kib": lua_kib}
    assert not host_maintenance_trial or exit_position is not None
    lean = await asyncio.gather(*(compare_lean_reader(seat, probe) for seat in seats.values()))
    journal = {}
    anomaly_samples = {}
    electrode_samples = {}
    dynamic_acid_samples = {}
    controller_inspection = {}
    pawn_values = {}
    remote_head_rotation = {}
    zone_wall_sources = {}
    save_clock = {}
    save_clock_continuity = {}
    weather_lease = None
    kill_volume_visits = {}
    nearby_pickup_scopes = {}
    host_stash = None
    avatar_clock = {}
    avatar_motion = {}
    avatar_appearance = {}
    avatar_outfit_observation = {}
    avatar_gait = None
    standing_mapping = {}
    if area == CROSSROADS:
        nearby_replies = await asyncio.gather(*(command(seat, "nearbypickupscope") for seat in seats.values()))
        for seat, reply in zip(seats, nearby_replies, strict=True):
            if reply == "unavailable":
                continue
            assert not reply.startswith("nearby pickup scope failed"), (seat, reply)
            generation, nearby_row_count = map(int, reply.split(","))
            frame = await wait_resident_status(runs[seat], lambda snapshot:
                snapshot.get("game", {}).get("map") == area
                and snapshot["game"].get(native_loose_pickup.VIEW_SCOPE) == generation, timeout=8)
            nearby_pickup_scopes[seat] = {"generation": generation, "nearby_rows": nearby_row_count,
                                          "published_status_sequence": frame["game"]["sequence"],
                                          "wrong_map_pawn_and_generation_refused": True}
        assert not nearby_pickup_scopes or set(nearby_pickup_scopes) == set(seats)
        visit_replies = await asyncio.gather(*(command(seat, "killvolumevisit") for seat in seats.values()))
        for seat, reply in zip(seats, visit_replies, strict=True):
            if reply == "unavailable":
                continue
            assert not reply.startswith("kill-volume visit comparison failed"), (seat, reply)
            count, overlaps, reloads, native_ms, lua_ms, native_kib, lua_kib = map(float, reply.split(","))
            kill_volume_visits[seat] = {"reads_per_path": int(count), "overlaps_vetoed": int(overlaps),
                                       "reloads_vetoed": int(reloads), "native_ms": native_ms, "lua_ms": lua_ms,
                                       "native_heap_growth_kib": native_kib, "lua_heap_growth_kib": lua_kib,
                                       "matched_current_driver_and_counters": True, "wrong_world_and_role_refused": True}
        assert not kill_volume_visits or set(kill_volume_visits) == set(seats)
        weather_reply = await command(guest, "weatherlease")
        if weather_reply != "unavailable":
            assert not weather_reply.startswith("weather lease comparison failed"), weather_reply
            count, native_ms, lua_ms, native_kib, lua_kib, *components = map(float, weather_reply.split(","))
            weather_lease = {"reads_per_path": int(count), "native_ms": native_ms, "lua_ms": lua_ms,
                             "native_heap_growth_kib": native_kib, "lua_heap_growth_kib": lua_kib,
                             "matched_stock_clock": True, "expired_render_lease_refused": True,
                             "wrong_world_pawn_driver_connection_instance_and_save_refused": True}
            if components:
                identities, passes, native_ms, lua_ms, native_kib, lua_kib = components
                assert identities == 12 and passes == 64, weather_reply
                weather_lease["components"] = {
                    "scope_fields": int(identities), "wrong_addresses_refused": int(identities) - 1,
                    "wrong_profile_refused": True, "daylight_only_scope_accepted": True,
                    "matched_stock_qualifier": True, "normal_native_scope_observed": True,
                    "reads_per_path": int(passes), "native_ms": native_ms, "lua_ms": lua_ms,
                    "native_heap_growth_kib": native_kib, "lua_heap_growth_kib": lua_kib,
                }
        stash_reply = await command(host, "hoststash")
        if stash_reply != "unavailable":
            assert not stash_reply.startswith("host stash comparison failed"), stash_reply
            combined, passes, native_ms, prior_ms, native_kib, prior_kib = map(float, stash_reply.split(","))
            assert combined in (0, 1), stash_reply
            combined = bool(combined)
            frame = await wait_resident_status(runs["host"], lambda snapshot:
                snapshot.get("game", {}).get("map") == area
                and snapshot["game"].get(native_stash.SETTING) is combined, timeout=8)
            host_stash = {"combined": combined, "passes_per_path": int(passes),
                          "native_ms": native_ms, "previous_ms": prior_ms,
                          "native_heap_growth_kib": native_kib, "previous_heap_growth_kib": prior_kib,
                          "matched_stock_owner_and_setting": True, "wrong_map_and_controller_refused": True,
                          "published_status_sequence": frame["game"]["sequence"]}

        def standing_controls(frame):
            game = frame.get("game", {})
            inputs = game.get("player_local_input", {})
            return (game.get("map") == area and inputs.get("state") == "standing"
                    and inputs.get("verification") == "verified" and inputs.get("stock_context") is True
                    and inputs.get("reduced_context") is False)

        await asyncio.gather(*(wait_resident_status(run, standing_controls) for run in runs.values()))
        mappings = await asyncio.gather(*(command(seat, "standingmapping") for seat in seats.values()))
        for seat, reply in zip(seats, mappings, strict=True):
            if reply == "unavailable":
                continue
            assert not reply.startswith("standing mapping comparison failed"), reply
            count, mask, reads, native_ms, lua_ms, native_kib, lua_kib = map(float, reply.split(","))
            standing_mapping[seat] = {"mapping_rows": int(count), "flag_mask": int(mask), "reads_per_path": int(reads),
                                      "native_ms": native_ms, "lua_ms": lua_ms, "native_heap_growth_kib": native_kib,
                                      "lua_heap_growth_kib": lua_kib, "all_standing_flags_matched": True,
                                      "wrong_scope_refused": True}
        gait = await command(host, "avatargait")
        assert gait != "unavailable" and not gait.startswith("avatar gait comparison failed"), gait
        native_ms, lua_ms, native_kib, lua_kib = map(float, gait.split(","))
        avatar_gait = {"writes_per_path": 64, "native_ms": native_ms, "lua_ms": lua_ms,
                       "native_heap_growth_kib": native_kib, "lua_heap_growth_kib": lua_kib,
                       "wrong_world_and_stale_binding_refused": True,
                       **dict(zip(("stock_walk_gait_writes", "stock_walk_posture_writes", "stock_walk_refused",
                                   "stock_walk_fallback"), gait_delta, strict=True))}
        motion = await command(host, "avatarmotion")
        assert motion != "unavailable" and not motion.startswith("avatar motion comparison failed"), motion
        for row in motion.split(";"):
            seat, native_ms, lua_ms, native_kib, lua_kib, aiming, sprinting, pawn_moving = row.split(",")
            avatar_motion[seat] = {"reads_per_path": 128, "native_ms": float(native_ms), "lua_ms": float(lua_ms),
                                   "native_heap_growth_kib": float(native_kib), "lua_heap_growth_kib": float(lua_kib),
                                   "aiming": aiming == "1", "sprinting": sprinting == "1", "moving": pawn_moving == "1",
                                   "stock_values_matched": True, "wrong_scope_refused": True}
        assert set(avatar_motion) == {"host", "guest"}, avatar_motion
        appearance = await command(host, "avatarappearance")
        assert appearance != "unavailable" and not appearance.startswith("avatar appearance comparison failed"), appearance
        for row in appearance.split(";"):
            seat, native_ms, lua_ms, native_kib, lua_kib, *outfit = row.split(",")
            avatar_appearance[seat] = {"reads_per_path": 128, "native_ms": float(native_ms), "lua_ms": float(lua_ms),
                                       "native_heap_growth_kib": float(native_kib), "lua_heap_growth_kib": float(lua_kib),
                                       "unchanged_models_matched": True, "in_place_edits": ["color", "eye", "head"],
                                       "wrong_scope_refused": True}
            if outfit:
                count, outfit_ms, previous_ms, outfit_kib, previous_kib, body, helmet, unarmed = outfit
                avatar_outfit_observation[seat] = {"passes_per_path": int(count), "native_ms": float(outfit_ms),
                    "previous_ms": float(previous_ms), "native_heap_growth_kib": float(outfit_kib),
                    "previous_heap_growth_kib": float(previous_kib), "body": body, "helmet": helmet,
                    "definitely_unarmed": unarmed == "1", "stock_outfit_matched": True, "wrong_scope_refused": True}
        assert set(avatar_appearance) == {"host", "guest"}, avatar_appearance
        assert not avatar_outfit_observation or set(avatar_outfit_observation) == set(avatar_appearance)
        clock_replies = await asyncio.gather(*(command(seat, "avatarclock") for seat in seats.values()))
        for seat, reply in zip(seats, clock_replies, strict=True):
            assert reply != "unavailable" and not reply.startswith("avatar clock comparison failed"), reply
            native_ms, lua_ms, native_kib, lua_kib = map(float, reply.split(","))
            avatar_clock[seat] = {"reads_per_path": 128, "native_ms": native_ms, "lua_ms": lua_ms,
                                  "native_heap_growth_kib": native_kib, "lua_heap_growth_kib": lua_kib,
                                  "game_clock_matched": True, "other_world_refused": True}
        rotations = await asyncio.gather(*(command(seat, "headrotation") for seat in seats.values()))
        for seat, reply in zip(seats, rotations, strict=True):
            if reply == "unavailable":
                continue
            assert not reply.startswith("head rotation comparison failed"), reply
            native_ms, lua_ms, native_kib, lua_kib = map(float, reply.split(","))
            remote_head_rotation[seat] = {"writes_per_path": 32, "native_ms": native_ms, "lua_ms": lua_ms,
                                          "native_heap_growth_kib": native_kib, "lua_heap_growth_kib": lua_kib,
                                          "all_angles_matched": True}
        for action, result in (("wallsources", zone_wall_sources), ("gameclock", save_clock)):
            replies = await asyncio.gather(*(command(seat, action) for seat in seats.values()))
            for seat, reply in zip(seats, replies, strict=True):
                if reply == "unavailable":
                    continue
                assert "comparison failed:" not in reply, (action, seat, reply)
                *scope, count, native_ms, lua_ms, native_kib, lua_kib = map(float, reply.split(","))
                record = {"passes_per_path": int(count), "native_ms": native_ms, "lua_ms": lua_ms,
                          "native_heap_growth_kib": native_kib, "lua_heap_growth_kib": lua_kib,
                          "matched_stock_values": True, "invalid_scope_refused": True}
                if action == "wallsources":
                    sources, *batch = scope
                    record["authored_overlap_sources"] = int(sources)
                    if batch:
                        authored, discovered, discovered_in_sync = map(int, batch[:3])
                        assert authored == int(sources) and discovered >= -1 and discovered_in_sync in (0, 1), reply
                        record["native_batch"] = {
                            "authored_overlap_sources": authored, "authored_batch_used_in_sync": True,
                            "discovered_overlap_sources": discovered if discovered >= 0 else None,
                            "discovery_batch_used_in_sync": bool(discovered_in_sync),
                        }
                        if batch[3:]:
                            repeats, reused_ms, fresh_ms, reused_kib, fresh_kib = batch[3:]
                            record["native_batch"]["wrapper_reuse"] = {
                                "passes_per_reader": int(repeats), "reused_ms": reused_ms, "fresh_ms": fresh_ms,
                                "reused_lua_heap_growth_kib": reused_kib, "fresh_lua_heap_growth_kib": fresh_kib,
                                "reused_in_sync": True, "invalid_wrapper_replaced": True,
                                "wrong_world_left_storage_unchanged": True,
                            }
                else:
                    game_seconds, verified_sequence = scope
                    record["local_save_game_seconds"] = game_seconds
                    if seat == "guest":
                        assert verified_sequence > 0, reply
                        record["native_lease_sequence_verified"] = int(verified_sequence)
                        record["other_connection_and_sequence_refused"] = True
                    else:
                        assert verified_sequence == 0, reply
                result[seat] = record
            assert not result or set(result) == set(seats), (action, result)
        if save_clock:
            def host_clock_report(frame):
                sample = frame.get("game", {}).get("native_world_view", {})
                return (sample.get("mode") == "sample" and sample.get("map") == area
                        and math.isfinite(sample.get("game_seconds", math.nan)))

            def guest_clock_report(frame, prior=None):
                game = frame.get("game", {})
                lease = game.get("native_guest_clock", {})
                return (game.get("state") == "connected" and game.get("map") == area and lease.get("map") == area
                        and lease.get("pawn") == game.get("pawns", {}).get("local", {}).get("name")
                        and lease.get("state") in {"armed", "projected"} and lease.get("epoch") == frame.get("zone_epoch")
                        and lease.get("sequence", 0) >= save_clock["guest"]["native_lease_sequence_verified"]
                        and lease.get("milliseconds", -1) >= 0
                        and (prior is None or (lease["epoch"] == prior["epoch"] and lease["pawn"] == prior["pawn"]
                                               and lease["sequence"] > prior["sequence"])))

            host_frame, first_frame = await asyncio.gather(
                wait_resident_status(runs["host"], host_clock_report, timeout=8),
                wait_resident_status(runs["guest"], guest_clock_report, timeout=8),
            )
            first = first_frame["game"]["native_guest_clock"]
            later = await wait_resident_status(runs["guest"], lambda frame: guest_clock_report(frame, first), timeout=8)
            save_clock_continuity = {"host_weather_clock": host_frame["game"]["native_world_view"],
                                     "guest_first_lease": first, "guest_later_lease": later["game"]["native_guest_clock"]}
        pawn_measurements = await asyncio.gather(*(command(seat, "pawnvalues") for seat in seats.values()))
        for seat, reply in zip(seats, pawn_measurements, strict=True):
            if reply == "unavailable":
                continue
            assert not reply.startswith("pawn scalar comparison failed"), reply
            counts, *lanes = reply.split(";")
            pawns, passes = map(int, counts.split(","))
            result = {"pawns": pawns, "passes_per_path": passes, "all_values_and_save_identities_matched": True,
                      "wrong_pawn_and_world_refused": True}
            for lane, numbers in zip(("geometry", "with_health"), lanes, strict=True):
                native_ms, lua_ms, native_kib, lua_kib = map(float, numbers.split(","))
                result[lane] = {"native_ms": native_ms, "lua_ms": lua_ms, "native_heap_growth_kib": native_kib,
                                "lua_heap_growth_kib": lua_kib}
            pawn_values[seat] = result
        inspections = await asyncio.gather(*(command(seat, "inspectcompare") for seat in seats.values()))
        for seat, reply in zip(seats, inspections, strict=True):
            if reply == "unavailable":
                continue
            assert not reply.startswith("inspection comparison failed"), reply
            count, passes, scoped, repeated, scoped_kib, repeated_kib = map(float, reply.split(","))
            controller_inspection[seat] = {"controllers": int(count), "passes_per_path": int(passes),
                                           "scoped_ms": scoped, "rechecked_ms": repeated,
                                           "scoped_heap_growth_kib": scoped_kib, "rechecked_heap_growth_kib": repeated_kib}
        reply = await command(host, "anomalysamples")
        if reply != "unavailable":
            assert not reply.startswith("anomaly sample comparison failed"), reply
            count, native_ms, lua_ms, native_kib, lua_kib = map(float, reply.split(","))
            anomaly_samples = {"anomaly_sample_comparison": {"actors": int(count), "passes_per_reader": 32,
                                "native_ms": native_ms, "lua_ms": lua_ms, "native_heap_growth_kib": native_kib,
                                "lua_heap_growth_kib": lua_kib, "all_samples_matched": True}}
        reply = await command(host, "electrodesamples")
        if reply != "unavailable":
            assert not reply.startswith("Electrode sample comparison failed"), reply
            count, native_ms, lua_ms, native_kib, lua_kib = map(float, reply.split(","))
            electrode_samples = {"electrode_sample_comparison": {"actors": int(count), "passes_per_reader": 32,
                                 "native_ms": native_ms, "lua_ms": lua_ms, "native_heap_growth_kib": native_kib,
                                 "lua_heap_growth_kib": lua_kib, "all_samples_matched": True, "wrong_scope_refused": True}}
        dynamic_acid_samples = {"dynamic_acid_sample_comparison": await compare_acid_reader(host, probe, dynamic=True)}
        async def journal_action(action, receipt):
            reply = await host.bridge.command("native-host-invite-fixture", action)
            assert reply["ack"]["message"] == receipt, reply

        await journal_action("open", "native_host_invite_journal_open")
        view = await wait_resident_status(runs["host"], lambda frame:
            frame["game"].get("native_host_invite_journal") == "journal"
            and frame["game"].get(native_package_handoff_journal.JOURNAL, {}).get("state") == "idle")
        await journal_action("close", "native_host_invite_journal_closed")
        await wait_resident_status(runs["host"], lambda frame: "native_host_invite_journal" not in frame["game"])
        journal = {"journal_open_and_close": view["game"][native_package_handoff_journal.JOURNAL]}
        if scheduler_enabled:
            assert "capped_idle" in scheduler, "The native scheduler needs a measured low-FPS idle sample"
            scheduler["commands"] = await verify_bridge_scheduler_commands(host, guest, command, area)
    return {"collector_modes": collector_modes, "exact_object_lookup": dict(zip(seats, object_paths, strict=True)),
            "native_bridge_lifecycle": bridge_lifecycle,
            "native_session_census": session_census,
            "world_scene_comparison": world_scene,
            "native_host_weather_comparison": native_host_weather,
            "native_pause_scope_comparison": pause_scope,
            "idle": idle, "guest_walking": moving,
            "guest_max_displacement_cm": displacement,
            "transport_idle": traffic(before, after_idle), "transport_guest_walking": traffic(before_movement, after_movement),
            "pawn_replication_rates": pawn_rates,
            "row_format_comparison": dict(zip(seats, rows, strict=True)),
            "status_row_reuse_comparison": dict(zip(seats, reused_rows, strict=True)),
            "status_number_comparison": dict(zip(seats, numeric_rows, strict=True)),
            "exit_position_comparison": exit_position,
            "switch_reader_comparison": dict(zip(seats, switches, strict=True)),
            "lean_reader_comparison": dict(zip(seats, lean, strict=True)),
            "zone_walls": {seat: frame["game"]["native_zone_wall"]
                           for seat, frame in zip(seats, wall_status, strict=True)},
            "guest_roster": {slot: row["name"] for slot, row in settled["game"]["pawns"].items()},
            "vitals_comparison": dict(zip(seats, comparison, strict=True)), **heartbeat, **guest_binding,
            **coarse, **journal, **anomaly_samples, **electrode_samples, **dynamic_acid_samples, **ready_roster,
            "controller_inspection_comparison": controller_inspection,
            "pawn_value_comparison": pawn_values,
            "avatar_clock_comparison": avatar_clock,
            "avatar_motion_comparison": avatar_motion,
            "avatar_appearance_comparison": avatar_appearance,
            "avatar_outfit_observation_comparison": avatar_outfit_observation,
            "avatar_gait_comparison": avatar_gait,
            "standing_mapping_comparison": standing_mapping,
            "local_bridge_scheduler": scheduler,
            "remote_head_rotation_comparison": remote_head_rotation,
            "zone_wall_source_comparison": zone_wall_sources,
            "save_game_clock_comparison": save_clock,
            "save_game_clock_continuity": save_clock_continuity,
            "guest_weather_lease_comparison": weather_lease,
            "kill_volume_visit_comparison": kill_volume_visits,
            "nearby_pickup_scope": nearby_pickup_scopes,
            "host_stash_status_comparison": host_stash}
