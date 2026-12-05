"""Route exact native stock tape presses, settlement and local projection."""

from dataclasses import dataclass
import re
import time
import uuid

from . import native_inventory_layout, native_mindcore, native_mosby_tape
from .native_gold import valid_guid
from .native_tape_profiles import DRILL, INSTRUCTIONS, PUMP, STONE


AUTHORITY = "native-resident-tape-authority"
PROJECT = "native-resident-tape-project"
NOTICE = "native-resident-tape-notice"
INPUT = b"native-resident-tape-input\t"
STATION_KIND = {STONE: "stone_maze", PUMP: "eather_pump", DRILL: "drill_test_results", INSTRUCTIONS: "drill_instructions"}
KIND_STATION = {kind: profile for profile, kind in STATION_KIND.items()}
PRESS_MAP = {kind: profile.map for kind, profile in KIND_STATION.items() if profile != INSTRUCTIONS}
PRESS_MAP["datasilo"] = INSTRUCTIONS.map
_REASON = re.compile(r"[a-z][a-z0-9_]{0,95}")


def parse_press(raw):
    if (record := native_inventory_layout.scoped_input(raw, INPUT)) and PRESS_MAP.get(record[2]) == record[0][3]:
        return record
    return None


def parse_reply(raw, request):
    rows = [line.split("\t") for line in raw[:-1].split("\n")] if len(raw) <= 4096 and raw.endswith("\n") else []
    action = request[1]
    if (not rows or len(rows[0]) != len(request) + 2 or not _REASON.fullmatch(rows[0][-1])
            or tuple(rows[0][:-1]) != (action + "-reply", "1", request[0], *request[2:])):
        raise RuntimeError("The stock tape receipt did not match the requested seat")
    status = rows[0][-1]
    if action in (PROJECT, NOTICE):
        if len(rows) == 1 and status in (("exchanged", "already_exchanged") if action == PROJECT else ("shown",)):
            return {"status": status}
    elif action == AUTHORITY and len(rows) == 2:
        _, area, _, pawn, kind, operation, blank, filled = request[2:]
        if kind == "mindcore":
            proof = native_mindcore.parse_proof(rows[1])
            if ((proof["map"], proof["pawn"], proof["operation"], proof["proof"])
                    == (area, pawn, f"native-mindcore-{operation}", status) and filled == "-"
                    and (proof["guid"] == blank or (blank, operation) == ("-", "preflight"))):
                return proof
        elif profile := KIND_STATION.get(kind):
            proof = native_mosby_tape.parse_exchange(rows[1])
            if ((proof["map"], proof["pawn"], proof["station"], proof["operation"], proof["state"])
                    == (area, pawn, profile.station, profile.verb(operation), status)
                    and (blank == "-" or proof["blank_guid"] == blank)
                    and proof["filled_guid"] == (None if filled == "-" else filled)):
                return proof
    if len(rows) == 1:
        raise RuntimeError(status)
    raise RuntimeError("The stock tape receipt did not verify the requested operation")


async def stock(host, bridge, pawn, kind, operation, blank, filled="-"):
    game = host.last_game
    scope, area, epoch = game.get("save_scope"), game.get("map"), host.zone_epoch
    owner = next((character for character, member in host.native_recipients().items()
                  if member.get("pawn") == pawn and member.get("connected")), None)
    if not owner or not isinstance(scope, str) or not re.fullmatch(r"[a-f0-9]{32}", scope) or scope == "0" * 32:
        raise RuntimeError("native_mosby_tape_resident_scope")
    proof = await bridge.command(AUTHORITY, scope, area, owner, pawn, kind, operation, blank, filled,
                                 timeout=3, update_status=False)
    member = host.native_recipients().get(owner, {})
    if ((host.zone_epoch, host.last_game.get("map"), host.last_game.get("save_scope"), member.get("pawn"))
            != (epoch, area, scope, pawn) or not member.get("connected")):
        raise RuntimeError("native_mosby_tape_resident_scope")
    return {**proof, "owner": owner}


@dataclass
class Offer:
    scope: tuple
    kind: str
    guid: str
    expires: float


class GuestTape:
    def __init__(self, client):
        self.client = client
        self.offer = None
        self.projection = None
        self.projection_deadline = self.project_after = 0.

    def scope(self):
        client = self.client
        if not (visit := client.stock_interaction_scope()):
            return None
        session, epoch, area, pawn = visit
        save = client.last_game.get("save_scope")
        if area in PRESS_MAP.values() and isinstance(save, str):
            return session, epoch, save, area, pawn
        return None

    async def notice(self, scope, message):
        if self.scope() != scope:
            return
        session, epoch, save, area, pawn = scope
        try:
            await self.client.bridge.command(NOTICE, area, epoch, f"{session}@{save}@{pawn}",
                                             message, timeout=.3, update_status=False)
        except (OSError, ValueError, RuntimeError, TimeoutError) as error:
            self.client.control.event("native_tape_notice_deferred", reason=str(error))

    async def project(self, scope, kind, blank, filled):
        if self.scope() != scope:
            return
        session, epoch, save, area, pawn = scope
        await self.client.bridge.command(PROJECT, area, epoch, f"{session}@{save}@{pawn}",
                                         kind, blank, filled, timeout=2, update_status=False)
        self.projection = None
        await self.notice(scope, "downloaded")

    async def press(self, scope, sequence, kind):
        client = self.client
        _, epoch, _, area, pawn = scope
        if kind == "datasilo":
            console = client.gameplay.get("host_world", {}).get(native_mindcore.SCENE, {})
            stage = console.get("status")
            if not console.get("installed") or stage not in (1, 2):
                await self.notice(scope, "locked")
                return
            kind = "mindcore" if stage == 1 else "drill_instructions"
        profile = KIND_STATION.get(kind)
        operation = uuid.uuid5(client.bridge.input_namespace, f"tape:{epoch}:{pawn}:{sequence}").hex
        offer = self.offer
        self.offer = None
        now = time.monotonic()
        if offer and (offer.scope, offer.kind) == (scope, kind) and now < offer.expires:
            if profile:
                result = await client.gameplay_action(profile.verb("convert"), operation, offer.guid)
                filled = result.get("filled_guid")
                if ((result.get("owner"), result.get("blank_guid")) !=
                        (client.invite["character_id"], offer.guid) or not valid_guid(filled) or filled == offer.guid
                        or result.get("effect") not in (profile.effect + "_exchanged", profile.effect + "_already_exchanged")):
                    raise RuntimeError("The stock tape conversion did not verify the acting character")
                self.projection = (scope, kind, offer.guid, filled)
                self.projection_deadline = time.monotonic() + 8
                self.project_after = time.monotonic() + .5
                await self.project(*self.projection)
            else:
                await self.notice(scope, "compiling")
                result = await client.gameplay_action(native_mindcore.UPLOAD, operation, offer.guid)
                if ((result.get("owner"), result.get("guid"), result.get("stock_status")) !=
                        (client.invite["character_id"], offer.guid, 2)):
                    raise RuntimeError("The MindCore compilation did not verify the acting character")
                await self.notice(scope, "compiled")
            return
        action = profile.verb("preflight") if profile else native_mindcore.PREFLIGHT
        result = await client.gameplay_action(action, operation, None)
        proof = result.get(profile.key if profile else native_mindcore.PROOF, {})
        if ((proof.get("map"), proof.get("operation"), proof.get("owner"))
                != (area, action, client.invite["character_id"])
                or (profile and proof.get("station") != profile.station)):
            raise RuntimeError("The stock tape offer did not verify the acting character")
        guid = proof.get("blank_guid" if profile else "guid")
        if not valid_guid(guid):
            await self.notice(scope, "missing")
        elif self.scope() == scope:
            self.offer = Offer(scope, kind, guid, now + 12)
            await self.notice(scope, "confirm_download" if profile else "confirm_upload")

    async def poll(self, active):
        client = self.client
        if client.bridge.resident_guest_native_status is not True:
            return
        scope = self.scope() if active else None
        if not scope or self.offer and self.offer.scope != scope:
            self.offer = None
        presses = client.bridge.resident_tape_inputs()
        if self.projection:
            now = time.monotonic()
            if self.projection[0] != scope or now >= self.projection_deadline:
                self.projection = None
            elif now >= self.project_after:
                self.project_after = now + .5
                try:
                    await self.project(*self.projection)
                except (OSError, ValueError, RuntimeError, TimeoutError) as error:
                    client.control.event("native_tape_projection_deferred", reason=str(error))
        if self.projection:
            return
        for press_scope, sequence, kind in presses:
            if not scope or press_scope != scope or self.scope() != scope:
                continue
            try:
                await self.press(scope, sequence, kind)
            except (OSError, ValueError, RuntimeError, TimeoutError) as error:
                client.control.event("native_tape_action_refused", reason=str(error), profile=kind)
                await self.notice(scope, "missing" if str(error) in ("native_mindcore_refused_durable_results_owner",
                                                                     "native_mindcore_refused_guest_results_unverified")
                                  else "unavailable")
