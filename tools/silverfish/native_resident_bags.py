"""Project and recover the exact stock bone bag owned by the admitted character."""

import asyncio
import base64
import math
import time
import uuid

from . import native_loot, native_resident_party, party
from .content_paths import item_class_name
from .local_bridge import LocalCommandNotSubmitted

FRAME = "native-resident-bag-frame"
CLAIM = "native-resident-bag-claim"
READ = "native-resident-bag-read"
APPLY = "native-resident-bag-apply"
RECEIPT = "native-resident-bag-receipt"
COMMANDS = {FRAME, CLAIM, READ, APPLY, RECEIPT}
BODY_COMMANDS = {FRAME, APPLY}
RECOVER = "native-wipe-recover"
PAGE = "native-resident-bag-page"
LEDGER = "native_backpacks"
PENDING = "native_bag_recovery_pending"
ABSENT = "native_bag_claim_absent"
BAG_BODY_LIMIT = 36 * 1024 * 1024


class BagRefused(RuntimeError):
    """The game checked the request and refused it before changing the bag."""


def valid_id(value):
    return native_resident_party.token(value)


def rows_from_reply(lines):
    rows = []
    for line in lines:
        fields = line.split("\t")
        if (len(fields) != 3 or len(fields[0]) != 32 or fields[0] != fields[0].upper()
                or not all(digit in "0123456789ABCDEF" for digit in fields[0]) or not item_class_name(fields[1])
                or not fields[2].startswith("(") or not fields[2].endswith(")")
                or len(fields[2].encode("utf-8")) > 8192 or any(ord(character) < 32 for character in fields[2])):
            raise RuntimeError("The bone bag returned an invalid typed inventory row")
        rows.append(line)
    return rows


def parse_reply(raw, request):
    if not raw.endswith("\n") or len(raw) > 24 * 1024:
        raise RuntimeError("The bone bag reply was malformed")
    first, *lines = raw.splitlines()
    receipt = first.split("\t")
    if (len(receipt) != 9 or receipt[:4] != ["native-resident-bag-reply", "1", request[0], request[1]]
            or receipt[4:7] != [request[4], request[3], request[6]]):
        raise RuntimeError("The bone bag reply did not match this visit")
    if receipt[7] == "error" and not lines and receipt[8] != "-":
        if receipt[8].startswith("mutation_unverified_"):
            raise RuntimeError(receipt[8])
        raise BagRefused(receipt[8])
    if receipt[7:] != ["accepted", "-"]:
        raise RuntimeError("The game did not accept the bone bag command")
    if request[1] == READ:
        rows = rows_from_reply(lines)
        if not 0 < len(rows) <= 6:
            raise RuntimeError("The bone bag reply did not have a complete item page")
        return {"rows": rows}
    if request[1] == FRAME and len(lines) == 1:
        bag, separator, serial = lines[0].partition("\t")
        if (separator and valid_id(bag) and serial.isascii() and serial.isdigit()
                and len(serial) <= 16 and 0 < int(serial) < 2**53):
            return {"pressed": (bag, int(serial))}
    if lines:
        raise RuntimeError("The bone bag reply contained unexpected rows")
    return {}


def host_scope(host):
    area = host.last_game.get("map")
    session, visit, scope = host.control.generation, host.zone_epoch, host.last_game.get("save_scope")
    if (host.last_game.get("state") == "hosting" and area
            and all(valid_id(value) for value in (session, visit, scope))):
        return session, visit, area, scope
    return None


def host_seat(host, owner):
    scope = host_scope(host)
    pawn = native_loot._scope(host, owner)
    if (scope and pawn and not host.transitioning and not host.stopping
            and not host.native_checkpoint_unsafe and not host.party.get("wipe")
            and owner not in host.party["pending_spawns"] and not host.party["players"].get(owner, {}).get("downed")):
        return *scope, pawn, owner
    return None


def guest_seat(client):
    visit = client.stock_interaction_scope()
    scope = client.last_game.get("save_scope")
    if visit and valid_id(scope):
        session, epoch, area, pawn = visit
        return session, epoch, area, scope, pawn, client.invite["character_id"]
    return None


class BagView:
    def __init__(self):
        self.bound = None
        self.next_at = 0.

    async def sync(self, bridge, seat, bags):
        if not seat:
            return None
        _, _, area, _, _, owner = seat
        visible = {key: row["position"]["location"] for key, row in bags.items()
                   if row["owner_id"] == owner and row["position"]["map"] == area}
        if not visible and seat != self.bound:
            return None
        now = time.monotonic()
        if now < self.next_at:
            return None
        self.next_at = now + .12
        rows = [(key, *visible[key]) for key in sorted(visible)[:128]]
        payload = ("".join("\t".join(map(str, row)) + "\n" for row in rows) or "-\n").encode("ascii")
        outcome = await bridge.command(FRAME, *seat, timeout=1, update_status=False, catalog_body=payload)
        self.bound = seat if rows else None
        press = outcome.get("pressed")
        if press and press[0] in visible:
            return press
        return None


class HostBags:
    def __init__(self):
        self.view = BagView()
        self.pending = {}
        self.recovered = {}
        self.last_error = None

    async def recover(self, host, bridge, owner, bag_id, operation):
        if not valid_id(bag_id) or not valid_id(operation):
            raise party.RuleError("native_wipe_bag_not_owned")
        seat = host_seat(host, owner)
        if not seat or bridge.local_bridge is None:
            raise party.RuleError("native_bag_unavailable")
        fingerprint = [RECOVER, bag_id, None]
        for receipt in host.party["receipts"].get(owner, ()):
            if receipt["id"] == operation:
                if receipt["request"] != fingerprint:
                    raise party.RuleError("operation_id_conflict")
                return receipt["result"]
        bag = host.party.get(LEDGER, {}).get(bag_id)
        if not bag or bag["owner_id"] != owner or bag["claimed"]:
            raise party.RuleError("native_wipe_bag_not_owned")
        origin = host.authoritative_pawns(host.roles()).get(owner)
        position = bag["position"]
        previous = self.pending.get(bag_id)
        if previous and (previous[1] != operation or previous[0][:4] != seat[:4] or previous[0][5] != owner):
            raise party.RuleError(PENDING)
        if not previous and (not origin or origin["map"] != position["map"] or seat[2] != position["map"]
                            or math.dist(origin["location"], position["location"]) > party.INTERACT_RANGE):
            raise party.RuleError("native_wipe_bag_out_of_range")
        escrow, count = bag["escrow"], bag["count"]
        if type(count) is not int or not 1 <= count <= 4096 or escrow.get("map") != position["map"]:
            raise party.RuleError("native_bag_escrow_unavailable")
        slot = escrow["slot"]
        self.pending[bag_id] = seat, operation
        try:
            await bridge.command(CLAIM, *seat, bag_id, slot, operation, str(count), timeout=2, update_status=False)
        except BagRefused as error:
            if previous:
                raise party.RuleError(PENDING) from error
            self.pending.pop(bag_id)
            raise party.RuleError(str(error)) from error
        except LocalCommandNotSubmitted as error:
            if not previous:
                self.pending.pop(bag_id, None)
            raise party.RuleError(PENDING) from error
        except (OSError, RuntimeError, TimeoutError, ValueError) as error:
            raise party.RuleError(PENDING) from error
        return self.complete(host, seat, bag_id, operation, bag)

    def complete(self, host, seat, bag_id, operation, bag):
        if seat[:4] != host_scope(host):
            raise party.RuleError(PENDING)
        owner = seat[5]
        count, position, slot = bag["count"], bag["position"], bag["escrow"]["slot"]
        if owner == "host":
            host.pending_host_save = True
        elif pawn := native_loot._scope(host, owner):
            host.queue_guest_save(owner, pawn)
        else:
            host.queue_resident_guest_departure(owner, seat[4])
            if owner not in host.pending_guest_saves:
                raise party.RuleError(PENDING)

        candidate = native_loot.copy_pending_loot(host.party, LEDGER, character=owner)
        candidate[LEDGER][bag_id] = {"owner_id": owner, "position": position, "count": count, "claimed": True}
        result = {"native_bag": bag_id, "count": count}
        receipts = candidate["receipts"][owner]
        receipts.append({"id": operation, "request": [RECOVER, bag_id, None], "result": result})
        del receipts[:-party.RECENT_ACTIONS]
        host.party = candidate
        self.pending.pop(bag_id, None)
        if owner != "host":
            self.recovered[operation] = (seat, bag_id, slot, count)
        host.control.event("native_resident_bag_recovered", owner=owner, operation_id=operation, **result)
        return result

    async def reconcile(self, host, bridge):
        scope = host_scope(host)
        pawn = native_loot._scope(host, "host")
        if not scope or not pawn:
            return
        for bag_id, (seat, operation) in self.pending.items():
            if seat[:4] == scope:
                break
        else:
            return
        bag = host.party[LEDGER][bag_id]
        try:
            await bridge.command(RECEIPT, *scope, pawn, seat[5], bag_id, bag["escrow"]["slot"], operation,
                                 str(bag["count"]), timeout=1, update_status=False)
        except BagRefused as error:
            if str(error) != ABSENT or scope != host_scope(host):
                raise
            self.pending.pop(bag_id)
        else:
            self.complete(host, seat, bag_id, operation, bag)

    async def page(self, host, bridge, owner, target):
        operation, separator, raw_offset = target.partition("@") if isinstance(target, str) else ("", "", "")
        old = self.recovered.get(operation)
        if (not separator or not old or not raw_offset.isascii() or not raw_offset.isdigit()
                or len(raw_offset) > 4 or not valid_id(operation)):
            raise party.RuleError("native_bag_receipt_unavailable")
        previous, bag, slot, count = old
        seat = host_seat(host, owner)
        offset = int(raw_offset)
        if not seat or seat[:4] != previous[:4] or owner != previous[5] or offset >= count:
            raise party.RuleError("native_bag_receipt_unavailable")
        try:
            reply = await bridge.command(READ, *seat, bag, slot, operation, str(count), str(offset),
                                         timeout=2, update_status=False)
        except BagRefused as error:
            raise party.RuleError(str(error)) from error
        rows = reply["rows"]
        body = ("\n".join(rows) + "\n").encode("utf-8")
        return {"native_bag_page": [bag, operation, offset, len(rows), base64.b64encode(body).decode("ascii")]}

    async def sync(self, host, bridge):
        from .native_inventory_death import visible_bags

        seat = host_seat(host, "host")
        if seat:
            for key, value in tuple(self.recovered.items()):
                if value[0][1:4] != seat[1:4]:
                    del self.recovered[key]
        try:
            await self.reconcile(host, bridge)
            press = await self.view.sync(bridge, seat, visible_bags(host.party, "host"))
            if press:
                bag, serial = press
                operation = uuid.uuid5(bridge.input_namespace, f"{seat[1]}:bone-bag:{bag}:{serial}").hex
                await self.recover(host, bridge, "host", bag, operation)
        except (OSError, RuntimeError, ValueError) as error:
            if str(error) != self.last_error:
                self.last_error = str(error)
                host.control.event("native_resident_bag_deferred", reason=str(error))
        else:
            self.last_error = None


class GuestBags:
    def __init__(self):
        self.view = BagView()
        self.job = None
        self.pending = None
        self.retry_at = 0.
        self.error = None

    async def retrieve(self, client, seat, bag, operation):
        result = await client.gameplay_action(RECOVER, operation, bag)
        count = result.get("count")
        if result.get("native_bag") != bag or type(count) is not int or not 1 <= count <= 4096:
            raise RuntimeError("The host did not return the exact bone bag claim")
        pieces = bytearray()
        offset = 0
        while offset < count:
            if guest_seat(client) != seat:
                raise RuntimeError("The bone bag visit changed")
            request = uuid.uuid5(client.bridge.input_namespace, f"{operation}:bone-bag-page:{offset}").hex
            reply = await client.gameplay_action(PAGE, request, f"{operation}@{offset}")
            page = reply.get("native_bag_page")
            if (type(page) is not list or len(page) != 5 or page[:3] != [bag, operation, offset]
                    or type(page[3]) is not int or not 1 <= page[3] <= min(6, count - offset)
                    or not isinstance(page[4], str) or len(page[4]) > 28 * 1024):
                raise RuntimeError("The host did not return the exact bone bag item page")
            body = base64.b64decode(page[4], validate=True)
            if not body.endswith(b"\n") or body.count(b"\n") != page[3] or len(pieces) + len(body) > BAG_BODY_LIMIT:
                raise RuntimeError("The host returned an invalid bone bag payload")
            pieces.extend(body)
            offset += page[3]
        if guest_seat(client) != seat:
            raise RuntimeError("The bone bag visit changed")
        await client.bridge.command(APPLY, *seat, bag, operation, str(count), catalog_body=bytes(pieces),
                                    timeout=4, update_status=False)
        client.control.event("native_resident_bag_inventory_applied", bag=bag, count=count)

    async def sync(self, client):
        seat = guest_seat(client)
        if self.job and self.job.done():
            try:
                self.job.result()
            except (OSError, RuntimeError, ValueError) as error:
                if str(error) in ("native_wipe_bag_not_owned", "native_wipe_bag_out_of_range",
                                  "native_inventory_wipe_recovery_backpack_capacity"):
                    self.pending = None
                if self.error != str(error):
                    self.error = str(error)
                    client.control.event("native_resident_bag_deferred", reason=str(error))
                self.retry_at = time.monotonic() + .5
            else:
                self.pending = None
                self.error = None
            self.job = None
        if self.pending and self.pending[0] != seat:
            await self.close()
        try:
            press = await self.view.sync(client.bridge, seat, client.gameplay.get(LEDGER, {}))
        except (OSError, RuntimeError, ValueError) as error:
            if self.error != str(error):
                self.error = str(error)
                client.control.event("native_resident_bag_deferred", reason=str(error))
            press = None
        if press and not self.pending:
            bag, serial = press
            operation = uuid.uuid5(client.bridge.input_namespace, f"{seat[1]}:bone-bag:{bag}:{serial}").hex
            self.pending = seat, bag, operation
        if self.pending and not self.job and time.monotonic() >= self.retry_at:
            self.job = asyncio.create_task(self.retrieve(client, *self.pending))

    async def close(self):
        self.pending = None
        if self.job:
            self.job.cancel()
            result = await asyncio.gather(self.job, return_exceptions=True)
            self.job = None
            if result and isinstance(result[0], BaseException) and not isinstance(
                    result[0], (asyncio.CancelledError, OSError, RuntimeError, ValueError)):
                raise result[0]
