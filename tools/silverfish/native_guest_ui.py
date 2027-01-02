"""Mirror stock guest inventory and the host's Journal into the isolated resident view."""

import asyncio
import base64
import contextlib
from hashlib import sha256
import math
import re
import time
import uuid
import zlib

from . import native_inventory_grant, party, runtime


ACTION = "native-guest-ui-read"
HEALTH = "native_guest_health"
HEALTH_PROJECT = runtime.GUEST_HEALTH_PROJECT
VITALS = runtime.GUEST_VITALS
MAX_BYTES = runtime.GUEST_UI_MAX_BYTES
_PICKUP_PREDECESSOR_TIMEOUT = 1.0
_DIGEST = re.compile(r"[0-9a-f]{64}")
_READY = re.compile(r"stock co-op inventory and Journal projected (\d+) (\d+) (\d+) (\d+) (\d+)"
                    r"(?: stock-menu-(refreshed|closed|deferred))?")


def bounded_health(health, maximum):
    return (type(health) in (int, float) and type(maximum) in (int, float)
            and 1 <= maximum <= 1_000_000 and 0 <= health <= maximum)


def _vital_values(frame, maximum):
    values = {}
    for field, limit in (("food", 200), ("regen", maximum), ("stim", 1_000_000), ("rads", 1_000_000)):
        value = frame.get(field)
        if type(value) in (int, float) and 0 <= value <= limit:
            values[field] = value
    for field in ("fatigue", "intox"):
        value = frame.get(field)
        if type(value) is int and 0 <= value <= 100:
            values[field] = value
    sickness = frame.get("sickness")
    if type(sickness) is int and -2**31 <= sickness < 2**31:
        values["sickness"] = sickness
    return values


def _matches_vital(current, expected):
    return expected is None or type(current) in (int, float) and math.isclose(current, expected, abs_tol=.01)


def health_frame(game, epoch, owner, member, player):
    if game.get("state") != "hosting" or not member.get("connected") or player.get("character_id") != owner:
        return None
    pawn = game.get("pawns", {}).get(member["alias"], {})
    if pawn.get("name") != member["pawn"]:
        return None
    health = 0 if player.get("downed") else pawn.get("health")
    maximum = pawn.get("max_health")
    if not bounded_health(health, maximum) or health == 0 and not player.get("downed"):
        return None
    frame = {"map": game["map"], "epoch": epoch, "owner": owner, "health": health, "maximum": maximum}
    frame.update(_vital_values(game.get(VITALS, {}).get(member["pawn"], {}), maximum))
    return frame


def validate(contents: bytes, area: str, character: str) -> str:
    if (not isinstance(contents, bytes) or not 0 < len(contents) <= MAX_BYTES
            or contents.count(b"\n") > 128 or not contents.endswith(b"\n")
            or not contents.startswith(f"{area}\t{character}\n".encode("ascii"))):
        raise ValueError("The co-op view is stale or has invalid bounds")
    return contents.decode("ascii")


async def capture(host, bridge, character: str, known) -> dict:
    recovery = ()
    pickup_coverage = None
    if isinstance(known, str) and "@" in known:
        known, _, baseline = known.partition("@")
        if not re.fullmatch(r"(?:0|[1-9][0-9]{0,15})", baseline) or int(baseline) >= 2**53:
            raise party.RuleError("invalid_coop_view_revision")
        recent = getattr(host, "guest_pickup_items", {}).get(character, {})
        pending = [guid for guid, revision in recent.items() if revision > int(baseline)]
        recovery = tuple(pending[:4])
        if len(pending) > len(recovery):
            pickup_coverage = recent[recovery[-1]]
    if known != "-" and (not isinstance(known, str) or not _DIGEST.fullmatch(known)):
        raise party.RuleError("invalid_coop_view_revision")
    owner = host.native_recipients().get(character)
    game = host.last_game
    if (not owner or not owner["connected"] or host.transitioning or host.stopping
            or host.native_checkpoint_unsafe or game.get("state") != "hosting"):
        raise party.RuleError("native_guest_ui_unavailable")
    path = None
    try:
        if game.get(runtime.GUEST_UI_MEMORY) is True and bridge.local_bridge is not None:
            options = {"pickup_guids": recovery} if recovery else {}
            snapshot, contents = await bridge.guest_ui_command(owner["pawn"], timeout=3, **options)
        else:
            nonce = uuid.uuid4().hex
            path = bridge.directory / f"native-guest-ui-{nonce}.tsv"
            snapshot = await bridge.command(ACTION, owner["pawn"], nonce, timeout=3)
        if (snapshot.get("state"), snapshot.get("map"), snapshot.get("ack", {}).get("message")) != (
                "hosting", game["map"], "captured co-op guest view"):
            raise RuntimeError("The host did not verify the co-op view")
        if path is not None:
            with path.open("rb") as file:
                contents = file.read(MAX_BYTES + 1)
        validate(contents, game["map"], character)
    finally:
        if path is not None:
            with contextlib.suppress(FileNotFoundError, PermissionError):
                path.unlink()
    digest = sha256(contents).hexdigest()
    result = {"map": game["map"], "epoch": host.zone_epoch, "owner": character, "digest": digest,
              "revision": native_inventory_grant.next_view_revision(host)}
    if pickup_coverage is not None:
        result["pickup_coverage"] = pickup_coverage
    if digest != known:
        result["payload"] = base64.b64encode(zlib.compress(contents, level=1)).decode("ascii")
    return {"native_guest_ui": result}


class GuestView:
    def __init__(self):
        self.next_poll = 0.0
        self.request = None
        self.request_for_stock = None
        self.pending_stock_refresh = None
        self.identity = None
        self.digest = "-"
        self.last_error = None
        self.health_receipt = None
        self.health_checked = None
        self.health_error = None
        self.inventory_lock = asyncio.Lock()
        self.pickup_changed = asyncio.Condition(self.inventory_lock)
        self.deferred_merges = {}
        self.inventory_visit = None
        self.full_revision = self.pickup_revision = 0
        self.pickup_revisions = {}
        self.pickup_covered = self.pickup_announced = 0
        self.next_pickup_recovery = 0.0

    async def close(self, *, preserve_stock=False):
        pending = (self.pending_stock_refresh or self.request_for_stock) if preserve_stock else None
        request, self.request = self.request, None
        self.request_for_stock = None
        self.pending_stock_refresh = pending
        if request is not None:
            request.cancel()
            with contextlib.suppress(asyncio.CancelledError, OSError, ValueError, RuntimeError):
                await request

    @staticmethod
    def inventory_scope(client):
        game = client.last_game
        pawn = game.get("pawns", {}).get("local", {}).get("name")
        identity = (client.host_session, client.zone_epoch, game.get("map"), pawn)
        if (game.get("state") == "connected" and all(identity) and identity[2] == client.expected_zone
                and game.get("save_scope") == uuid.UUID(client.invite["character_id"]).hex):
            return identity
        return None

    def stock_view(self, client):
        if client.last_game.get("native_inventory_view", {}).get("state") == "stock":
            return self.inventory_scope(client)
        return None

    def inventory_needs_refresh(self, client):
        scope = self.inventory_scope(client)
        return scope is not None and scope in (self.pending_stock_refresh, self.request_for_stock)

    def queue_stock_inventory(self, client):
        """Coalesce committed pickups, including those made before the inventory opens."""
        if scope := self.inventory_scope(client):
            self.pending_stock_refresh = scope
            self.next_poll = 0.0

    def stock_refresh_ready(self, client):
        if client.last_game.get(runtime.NATIVE_RESIDENT_GUEST_STATUS) is True:
            # Resident guests reconcile through the stock inventory screen.
            # A pending refresh alone cannot run or wake the update loop.
            return False
        return ((self.request_for_stock is not None and self.request is not None and self.request.done())
                or (self.pending_stock_refresh is not None and self.request is None))

    def _visit_revisions(self, scope):
        if scope != self.inventory_visit:
            self.inventory_visit = scope
            self.full_revision = self.pickup_revision = 0
            self.pickup_revisions.clear()
            self.deferred_merges.clear()
            self.pickup_covered = self.pickup_announced = 0
            self.next_pickup_recovery = 0.0

    async def present_pickup(self, client, scope, operation, claim, row, present):
        # The second reply may have returned to its caller before we can apply
        # it. Keep the same local retry policy when a late predecessor releases
        # the queued grant. Never reclaim the item or hold the lock during backoff.
        delays = iter((.05, .15, .30) if client.last_game.get(runtime.NATIVE_RESIDENT_GUEST_STATUS) is True else ())
        while True:
            try:
                return await self._present_pickup(client, scope, operation, claim, row, present)
            except (OSError, RuntimeError, ValueError) as error:
                delay = next(delays, None)
                interrupted = isinstance(error, (runtime.LocalCommandNotSubmitted,
                                                 runtime.LocalCommandReplyUnavailable, TimeoutError))
                if delay is None or not (interrupted or str(error) in (
                        "native_inventory_grant_refused_stack", "world_loot_retirement_pending")):
                    raise
            await asyncio.sleep(delay)

    async def _present_pickup(self, client, scope, operation, claim, row, present):
        owner = client.invite["character_id"]
        guid, text, revision = row.get("guid"), row.get("text"), row.get("revision")
        item_class = claim.get("class_path")
        if (not isinstance(guid, str) or not isinstance(text, str) or not isinstance(item_class, str)
                or (row.get("map"), row.get("epoch"), row.get("owner"), claim.get("claimed_by", claim.get("owner"))) !=
                    (scope[2], scope[1], owner, owner)
                or guid != claim.get("inventory_guid", claim.get("guid"))
                or type(revision) is not int or not 0 < revision < 2**53):
            return None, False
        try:
            _, _, _, units = native_inventory_grant.parse_item(f"{guid}@{item_class}@{text}")
        except ValueError:
            return None, False
        if units:
            return None, False
        merge = claim.get("stack_merge")
        if merge is not None and not isinstance(merge, dict):
            return None, False
        previous = merge.get("before") if merge else None
        if previous is not None and (type(previous) is not int or not 0 < previous < 2**31):
            return None, False
        predecessor = (row.get("previous_item", 0) if previous is not None
                       and client.last_game.get(runtime.NATIVE_RESIDENT_GUEST_STATUS) is True else 0)
        if type(predecessor) is not int or not 0 <= predecessor < revision:
            return None, False
        async with self.pickup_changed:
            if client.stock_interaction_scope() != scope or self.inventory_scope(client) != scope:
                return None, False
            self._visit_revisions(scope)
            # World grants add the transferred units to the owner's live stack.
            # Applying a newer delta first would suppress its predecessor as a
            # stale row. Release the inventory lock while that reply is in flight.
            def ready():
                return self.inventory_visit != scope or predecessor <= max(
                    self.full_revision, self.pickup_revisions.get(guid, 0))

            if not ready():
                try:
                    async with asyncio.timeout(_PICKUP_PREDECESSOR_TIMEOUT):
                        await self.pickup_changed.wait_for(ready)
                except TimeoutError:
                    # A lost first reply can take longer than a normal handoff.
                    # Release this request and retain just its confirmed grant.
                    if not ready():
                        if self.inventory_scope(client) == scope:
                            self.deferred_merges.setdefault((guid, predecessor), (operation, claim, row, present))
                            if len(self.deferred_merges) > party.RECENT_ACTIONS:
                                del self.deferred_merges[next(iter(self.deferred_merges))]
                        return None, False
                if (self.inventory_visit != scope or client.stock_interaction_scope() != scope
                        or self.inventory_scope(client) != scope):
                    return None, False
            if revision <= max(self.full_revision, self.pickup_revisions.get(guid, 0)):
                return None, True
            args = guid, item_class, text, "-" if previous is None else str(previous)
            projected = await present(inventory=args)
            if projected is None or "pickup_inventory_result" not in projected:
                return projected, False
            outcome = projected.pop("pickup_inventory_result")
            if client.stock_interaction_scope() != scope or self.inventory_scope(client) != scope:
                return None, False
            # Independent items can arrive in either order. Full views still
            # need to include every applied pickup.
            self.pickup_revisions[guid] = revision
            self.deferred_merges.pop((guid, predecessor), None)
            self.pickup_changed.notify_all()
            self.pickup_revision = max(revision, self.pickup_revision)
            previous_pickup = row.get("previous_pickup")
            if type(previous_pickup) is int and 0 <= previous_pickup < revision and previous_pickup <= self.pickup_covered:
                self.pickup_covered = max(self.pickup_covered, revision)
            self.digest = "-"
            client.control.event("native_pickup_inventory_applied", operation_id=operation, outcome=outcome,
                                 guid=guid, revision=revision, item_bytes=len(text.encode("utf-8")))
            following = self.deferred_merges.pop((guid, revision), None)
        if following:
            try:
                await self.present_pickup(client, scope, *following)
            except (OSError, ValueError, RuntimeError) as error:
                self.queue_stock_inventory(client)
                client.control.event("native_world_pickup_projection_deferred", operation_id=following[0], reason=str(error))
        return projected, True

    async def sync_health(self, client, active, *, meal_sequence=0, vitals_use_sequence=0):
        game, frame = client.last_game, client.gameplay.get(HEALTH)
        if not active or game.get("state") != "connected":
            self.health_receipt = self.health_checked = self.health_error = None
            return
        if not isinstance(frame, dict) or time.monotonic() - client.gameplay_seen >= 2:
            return
        character = client.invite["character_id"]
        area, epoch, session = game.get("map"), client.zone_epoch, client.host_session
        if (not session or not epoch or area != client.expected_zone
                or (frame.get("owner"), frame.get("map"), frame.get("epoch")) != (character, area, epoch)):
            return
        token = uuid.UUID(character).hex
        pawn = game.get("pawns", {}).get("local", {})
        name = pawn.get("name")
        guard = game.get("native_client_damage", {})
        health, maximum = frame.get("health"), frame.get("maximum")
        if (game.get("save_scope") != token or not name or guard.get("pawn") != name
                or guard.get("dead") is not False or not bounded_health(health, maximum)):
            return
        identity = (session, character, area, epoch, name)
        checked = (identity, client.gameplay_seen, meal_sequence, vitals_use_sequence)
        vitals = _vital_values(frame, maximum)
        receipt = (identity, health, maximum)
        if self.health_checked == checked:
            return
        self.health_checked = checked
        current, current_maximum = pawn.get("health"), pawn.get("max_health")
        current_vitals = game.get(VITALS, {}).get(name, {})
        if (self.health_receipt == receipt
                and (current is None or _matches_vital(current, health)) and current_maximum == maximum
                and all(_matches_vital(current_vitals.get(field), value) for field, value in vitals.items())):
            return
        if "rads" in vitals:
            fields = runtime.GUEST_VITAL_FIELDS
        elif "sickness" in vitals:
            fields = runtime.GUEST_VITAL_FIELDS[:6]
        elif "fatigue" in vitals or "intox" in vitals:
            fields = runtime.GUEST_VITAL_FIELDS[:5]
        else:
            fields = ("food", "regen", "stim") if "stim" in vitals else ("food", "regen") if vitals else ()
        values = [str(vitals.get(field, "-")) for field in fields]
        if game.get(runtime.NATIVE_RESIDENT_GUEST_STATUS) is True:
            values.append(f"vitals:{meal_sequence}:{vitals_use_sequence}")
        try:
            updated = await client.bridge.command(HEALTH_PROJECT, area, session, epoch, token, name,
                                                  str(health), str(maximum), *values, timeout=1.5)
            current_game = client.last_game
            if ((client.host_session, client.invite["character_id"], client.expected_zone, client.zone_epoch)
                    != (session, character, area, epoch)
                    or (current_game.get("state"), current_game.get("map"), current_game.get("save_scope"),
                        current_game.get("pawns", {}).get("local", {}).get("name")) != ("connected", area, token, name)):
                return
            if updated.get(runtime.GUEST_HEALTH_REPLY) is True:
                updated = client.bridge.remember_local_guest_health(current_game, updated)
            else:
                projected = updated.get(VITALS, {}).get(name, {})
                if ((updated.get("state"), updated.get("map"), updated.get("save_scope")) != ("connected", area, token)
                        or updated.get("pawns", {}).get("local", {}).get("name") != name
                        or updated.get("ack", {}).get("message") != runtime.GUEST_HEALTH_PROJECTED
                        or not all(_matches_vital(projected.get(field), value) for field, value in vitals.items())):
                    raise RuntimeError("The isolated stock health view did not verify")
        except (OSError, RuntimeError) as error:
            reason = str(error)
            if self.health_error != reason:
                self.health_error = reason
                client.control.event("native_guest_health_unavailable", reason=reason)
            return
        self.health_receipt, self.health_error = receipt, None
        client.last_game = updated

    async def sync(self, client, active):
        game = client.last_game
        if game.get(runtime.NATIVE_RESIDENT_GUEST_STATUS) is True:
            # The native guest owner cannot consume the Lua inventory projection.
            return
        if not active or not game.get("save_scope") or not client.zone_epoch:
            await self.close()
            return
        character = client.invite["character_id"]
        token = uuid.UUID(character).hex
        if game.get("save_scope") != token:
            await self.close()
            return
        area, epoch = game["map"], client.zone_epoch
        identity = (client.host_session, epoch, area)
        scope = self.inventory_scope(client)
        pending = self.pending_stock_refresh if self.pending_stock_refresh == scope else None
        if self.identity != identity:
            await self.close()
            self.identity, self.digest, self.next_poll = identity, "-", 0.0
        self.pending_stock_refresh = pending
        if self.request is not None and self.request.done():
            request, self.request = self.request, None
            requested_stock, self.request_for_stock = self.request_for_stock, None
            try:
                reply = request.result()
                # A pickup arrived after this request started. Use one fresh view for all resulting changes.
                if not pending and (requested_stock is None or requested_stock == scope):
                    refresh = requested_stock is not None and requested_stock == self.stock_view(client)
                    projected = await self.receive(client, reply["native_guest_ui"], area, epoch, character,
                                                   refresh_stock=refresh)
                    if not projected and requested_stock is not None:
                        self.pending_stock_refresh = requested_stock
                    self.last_error = None
            except (KeyError, TypeError, OSError, RuntimeError, ValueError, zlib.error) as error:
                if requested_stock is not None and requested_stock == self.inventory_scope(client):
                    self.pending_stock_refresh = requested_stock
                description = str(error)
                if description != self.last_error:
                    event = ("native_stock_inventory_refresh_unavailable" if requested_stock is not None
                             else "native_guest_ui_unavailable")
                    client.control.event(event, reason=description)
                    self.last_error = description
        now = time.monotonic()
        self._visit_revisions(scope)
        announced = getattr(client, "gameplay", {}).get(native_inventory_grant.PICKUP_REVISION)
        if type(announced) is int and self.pickup_announced < announced < 2**53:
            if self.pickup_announced <= self.pickup_covered:
                # Give the exact claim reply a short chance to update the stock backpack first.
                self.next_pickup_recovery = now + .15
            self.pickup_announced = announced
        if (scope is not None and self.request is None and self.pending_stock_refresh is None
                and self.pickup_announced > self.pickup_covered and now >= self.next_pickup_recovery):
            self.next_pickup_recovery = now + .75
            self.queue_stock_inventory(client)
            client.control.event("native_pickup_inventory_recovery_requested", revision=self.pickup_announced)
        if self.request is None and now >= self.next_poll:
            self.next_poll = now + 3
            self.request_for_stock = self.pending_stock_refresh
            self.pending_stock_refresh = None
            digest = f"{self.digest}@{self.pickup_covered}"
            self.request = asyncio.create_task(client.gameplay_action(ACTION, uuid.uuid4().hex, digest))

    async def _refresh_stock_screen(self, client, scope):
        if scope is not None and scope == self.stock_view(client):
            before = client.last_game
            updated = await client.bridge.command("native-inventory-stock-refresh", scope[1], timeout=4)
            if client.last_game is before and scope == self.stock_view(client):
                client.last_game = updated

    async def receive(self, client, result, area, epoch, character, *, layout_sequence=None, refresh_stock=False):
        scope = self.inventory_scope(client)
        revision = result.get("revision", 0)
        pickup_coverage = result.get("pickup_coverage", revision)
        if (type(revision) is not int or not 0 <= revision < 2**53
                or type(pickup_coverage) is not int or not 0 <= pickup_coverage <= revision):
            raise ValueError("Invalid co-op inventory revision")
        async with self.inventory_lock:
            if scope != self.inventory_scope(client):
                return False
            self._visit_revisions(scope)
            if revision < max(self.full_revision, self.pickup_revision):
                return False
            projected = await self._receive(client, result, area, epoch, character, layout_sequence, refresh_stock)
            if projected and scope == self.inventory_scope(client):
                self.full_revision = revision
                self.pickup_covered = max(self.pickup_covered, pickup_coverage)
                self.pickup_revisions.clear()
                self.pickup_changed.notify_all()
            return projected

    async def _receive(self, client, result, area, epoch, character, layout_sequence, refresh_stock):
        digest = result["digest"]
        if ((result["map"], result["epoch"], result["owner"]) != (area, epoch, character)
                or (client.last_game.get("map"), client.zone_epoch) != (area, epoch)
                or not isinstance(digest, str) or not _DIGEST.fullmatch(digest)):
            raise ValueError("The co-op view belongs to another visit")
        if digest == self.digest:
            if refresh_stock:
                await self._refresh_stock_screen(client, self.stock_view(client))
            return True
        encoded = result["payload"]
        if not isinstance(encoded, str) or len(encoded) > 27_000:
            raise ValueError("Invalid co-op view encoding")
        stream = zlib.decompressobj()
        contents = stream.decompress(base64.b64decode(encoded, validate=True), MAX_BYTES + 1)
        if not stream.eof or stream.unused_data or sha256(contents).hexdigest() != digest:
            raise ValueError("Invalid co-op view content")
        projected = await self.project(client, character, validate(contents, area, character),
                                       layout_sequence=layout_sequence, refresh_stock=refresh_stock)
        if projected:
            self.digest = digest
        return projected

    async def refresh(self, client, *, layout_sequence=None, allow_local_pending=False):
        """Project a newly committed inventory while the requesting screen is still mounted."""
        scope = self.inventory_scope(client)
        await self.close(preserve_stock=layout_sequence is not None)
        if layout_sequence is not None:
            self.digest = "-"
        area, epoch = client.last_game.get("map"), client.zone_epoch
        character = client.invite["character_id"]
        try:
            if scope != self.inventory_scope(client):
                raise RuntimeError("The stock inventory refresh belongs to an earlier visit")
            self._visit_revisions(scope)
            reply = await client.gameplay_action(ACTION, uuid.uuid4().hex, f"-@{self.pickup_covered}")
            if scope != self.inventory_scope(client):
                raise RuntimeError("The stock inventory refresh belongs to an earlier visit")
            if not await self.receive(client, reply["native_guest_ui"], area, epoch, character,
                                      layout_sequence=layout_sequence, refresh_stock=layout_sequence is not None):
                self.queue_stock_inventory(client)
                if layout_sequence is not None or allow_local_pending:
                    return
                raise RuntimeError("The local inventory changed before reconciliation")
        except (KeyError, TypeError, OSError, RuntimeError, ValueError, zlib.error):
            if scope == self.inventory_scope(client):
                self.queue_stock_inventory(client)
            raise
        self.identity = (client.host_session, epoch, area)
        self.next_poll = time.monotonic() + 3

    async def project(self, client, character, contents, *, layout_sequence=None, refresh_stock=False):
        bridge, game = client.bridge, getattr(client, "last_game", {})
        path = None
        epoch = getattr(client, "zone_epoch", None)
        menu_scope = self.stock_view(client) if refresh_stock else None
        try:
            if game.get(runtime.GUEST_UI_MEMORY) is True and bridge.local_bridge is not None:
                options = {"layout_sequence": layout_sequence} if layout_sequence is not None else {}
                if menu_scope is not None:
                    options["refresh_epoch"] = menu_scope[1]
                response, _ = await bridge.guest_ui_command(character, payload=contents.encode("ascii"), **options)
                if (response.get("state"), response.get("map"), response.get("save_scope")) != (
                        "connected", game.get("map"), uuid.UUID(character).hex):
                    raise RuntimeError("The resident stock view belongs to another guest or visit")
            else:
                nonce = uuid.uuid4().hex
                path = bridge.directory / f"native-guest-ui-{nonce}.tsv"
                runtime.write_text(path, contents, newline="")
                layout = (layout_sequence,) if layout_sequence is not None else ()
                response = await bridge.command("native-guest-ui-project", character, nonce, *layout, timeout=4)
            bytes_used = response.get(runtime.GUEST_UI_PROJECTION_BYTES)
            if bytes_used is not None:
                current = client.last_game
                if ((current.get("state"), current.get("map"), current.get("save_scope"),
                     current.get("pawns", {}).get("local", {}).get("name"), client.zone_epoch)
                        != ("connected", response["map"], response["save_scope"], response["pawn"], epoch)):
                    return False
            message = response.get("ack", {}).get("message", "")
            if message == "stock personal inventory update pending":
                return False
            receipt = _READY.fullmatch(message)
            if not receipt:
                raise RuntimeError("The isolated guest inventory and Journal did not verify")
            items, notes, quests, completed, attachments = map(int, receipt.groups()[:5])
            menu = receipt[6]
            evidence = dict(items=items, notes=notes, quests=quests, completed=completed, attachments=attachments)
            if bytes_used is None:
                client.last_game = response
            else:
                evidence["local_reply_bytes"] = bytes_used
            if menu is not None:
                evidence["stock_menu"] = menu
            if menu_scope and menu in (None, "deferred"):
                await self._refresh_stock_screen(client, menu_scope)
            client.control.event("native_guest_ui_projected", **evidence)
            return True
        finally:
            if path is not None:
                with contextlib.suppress(FileNotFoundError, PermissionError):
                    path.unlink()
