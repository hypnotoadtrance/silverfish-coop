"""Exercise real Direct IP packet loss in the isolated pair's existing guest."""

from contextlib import ExitStack, contextmanager
from hashlib import sha256
import time

from tools.silverfish import link, runtime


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


def _event(worker, since, name, **fields):
    from ._native_resident_host_detached_save_fixture import worker_events

    return next((row for row in worker_events(worker.control)
                 if row.get("event") == name and row.get("time_unix", 0) >= since
                 and all(row.get(key) == value for key, value in fields.items())), None)


async def guest(shared, client, identity, role_frame):
    from ._native_resident_host_detached_save_fixture import fingerprint, message, wait_for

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

    initial = await wait_for(live, "the current fully joined guest before packet loss", timeout=18)
    current.update(pawn=initial["pawns"]["local"]["name"],
                   sequence=role_frame(initial, "guest", client.bridge, area=current["map"]))
    assert engine.pid == current["pid"] and transport.runtime_id
    runtime_id = transport.runtime_id
    files = fingerprint(engine.profile)
    runtime.write_json(_path(shared, "a", "armed"), current)
    ready = await message(_path(shared, "b", "ready"), lambda row: _matches(current, row)
                          and row.get("guest_pid") == engine.pid)
    old_link = transport._protocol
    cutoff = time.time()
    started = time.monotonic()
    with drop_guest_datagrams(transport, peer) as dropped:
        await wait_for(lambda: old_link.terminated and not transport.connected,
                       "a real guest QUIC timeout", timeout=24)
        assert dropped["send"] > 0 and old_link.session_end is None
        runtime.write_json(_path(shared, "a", "offline"), {**current, "dropped": dict(dropped)})
        await message(_path(shared, "b", "reserved"), lambda row: _matches(current, row)
                      and row.get("pid") == ready["pid"], timeout=12)
    released = time.monotonic()

    def resumed():
        frame = live()
        if (frame and transport._protocol is not old_link and client.gameplay_seen > released
                and frame.get("sequence", 0) > current["sequence"]
                and _event(client, cutoff, "client_link_authenticated", character_id=current["character"],
                           resumed=True)):
            return frame
        return None

    after = await wait_for(resumed, "automatic admission and fresh play on a replacement QUIC link", timeout=38)
    assert transport.runtime_id == runtime_id and fingerprint(engine.profile) == files
    bound = await message(_path(shared, "b", "outcome"), lambda row: _matches(current, row)
                          and row.get("pid") == ready["pid"] and row.get("verified") is True)
    latest = {**current, "pawn": after["pawns"]["local"]["name"],
              "sequence": role_frame(after, "guest", client.bridge, area=current["map"])}
    runtime.write_json(_path(shared, "a", "outcome"), {
        **latest, "verified": True, "previous_pawn": current["pawn"], "host_pid": ready["pid"],
        "host_guest_pawn": bound["host_guest_pawn"], "new_quic_link": True, "dropped": dict(dropped),
        "outage_seconds": round(released - started, 3), "same_runtime": True, "save_unchanged": True,
    })
    return latest


async def _inventory(bridge, identity, pawn):
    body = await bridge.capture_guest_inventory(*(identity[key] for key in KEY), pawn)
    layout, profile, *items = body.splitlines()
    assert layout.startswith(b"inventory-layout\t") and profile.startswith(b"character-profile\t1\t"), body[:200]
    # The layout header has a live sequence. The stock profile and owned rows must be unchanged.
    return {"item_count": len(items), "sha256": sha256(b"\n".join([profile, *sorted(items)])).hexdigest()}


async def host(shared, engine, worker, evidence, character, bound, checkpoint, role_frame):
    from ._native_resident_host_detached_save_fixture import fingerprint, message, wait_for
    from ._native_stock_zone_travel_fixture import assert_checkpoint_unchanged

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
    inventory = await _inventory(engine.bridge, current, pawn)
    ready = {**current, "guest_pid": armed["pid"], "previous_host_guest_pawn": pawn, "revision": revision}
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
    runtime.write_json(_path(shared, "b", "reserved"), ready)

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
    assert await _inventory(engine.bridge, current, recovered) == inventory
    mirror = assert_checkpoint_unchanged(engine, checkpoint, revision, files)
    runtime.write_json(_path(shared, "b", "outcome"), {
        **ready, "verified": True, "host_guest_pawn": recovered, "lease_reserved_and_reclaimed": True,
        "same_unreal_driver": True, "new_quic_link": True,
        "inventory": inventory, "save_unchanged": True, "prior_checkpoint_mirror": mirror,
    })
    return recovered
