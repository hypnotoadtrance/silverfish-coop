"""Offer the exact Missing Contact handoff on the host's stock Journal."""

from contextlib import suppress
from dataclasses import dataclass
import re
import time
import uuid

from . import native_finite_shop, native_host_dig_live as dig, native_inventory, native_shop_view, party
from .native_computer_board import MISSING_CONTACT
from .native_downed_markers import character_id
from .native_gold import valid_guid
from .resident_projection_retry import projection_binding


JOURNAL = "native_package_handoff_journal"
INTENT = "native_package_handoff_intent"
JOURNAL_ROW = "native-package-handoff-journal"
INTENT_ROW = "native-package-handoff-intent"
FIXTURE = "native-package-handoff-journal-fixture"
_OFFER = "native-package-handoff-offer"
_CLEAR = "native-package-handoff-clear"
_RESULT = "native-package-handoff-result"
_LEASE = 5.0
_PHASES = {"idle", "choosing", "submitting", "transferred", "refused"}
_FIXTURES = {"open", "close", "handoff-open", "handoff-next", "handoff-confirm", "handoff-back"}
RESIDENT = "native-resident-package-handoff"
RESIDENT_JOURNAL = "native-resident-package-journal"
RESIDENT_INTENT = "native-resident-package-intent"
FRAME = "native_resident_package_delivery"
ACK = "native_resident_package_ack"
PACKAGE_CLASS = "/Game/Classes/Items/Key_Items/Package_Item_FarmHouse.Package_Item_FarmHouse_C"


def _token(value):
    return isinstance(value, str) and value != "0" * 32 and party.REQUEST_ID.fullmatch(value) is not None


def _journal_pawn(area, value):
    if not isinstance(value, str) or not isinstance(area, str):
        return False
    leaf = area.rsplit("/", 1)[-1]
    prefix = f"Player_FP_C {area}.{leaf}:PersistentLevel.Player_FP_C_"
    return re.fullmatch(re.escape(prefix) + r"[0-9]{1,10}", value) is not None


def parse_resident(fields, game):
    tag = fields[0]
    area = game.get("map")
    if (len(fields) != (7 if tag == RESIDENT_JOURNAL else 6) or
            (game.get("mode"), game.get("state")) != ("host", "hosting") or
            area not in dig._HANDOFF_MAPS or fields[1] != area or not _journal_pawn(area, fields[2])
            or re.fullmatch(r"[1-9][0-9]{0,19}", fields[3]) is None or int(fields[3]) >= 2**64):
        raise ValueError("Invalid resident package Journal scope")
    pawn, visit = fields[2:4]
    if tag == RESIDENT_JOURNAL:
        state, token, guid = fields[4:]
        if (JOURNAL in game or state not in _PHASES or token != "-" and not _token(token)
                or token == "-" and state in ("choosing", "submitting") or guid != "-" and not valid_guid(guid)):
            raise ValueError("Invalid resident package Journal observation")
        game[JOURNAL] = dict(map=area, pawn=pawn, visit=visit, state=state,
                             offer_id=None if token == "-" else token, guid=None if guid == "-" else guid)
    else:
        token, character = fields[4:]
        view = game.get(JOURNAL, {})
        if (tag != RESIDENT_INTENT or INTENT in game or character == "host" or not character_id(character)
                or (view.get("pawn"), view.get("visit"), view.get("state"), view.get("offer_id")) !=
                (pawn, visit, "submitting", token)):
            raise ValueError("Invalid resident package Journal intent")
        game[INTENT] = dict(map=area, pawn=pawn, visit=visit, offer_id=token, character_id=character)


def _package(guid, class_path, body):
    if class_path != PACKAGE_CLASS:
        raise ValueError("The Journal did not carry the sealed Missing Contact package")
    return native_finite_shop.parse_purchased_row(("", guid, class_path, body))


def parse_reply(raw, request):
    rows = [line.split("\t") for line in raw[:-1].split("\n")] if len(raw) <= 70_000 and raw.endswith("\n") else []
    if (len(request) < 7 or not rows or len(rows[0]) != 9 or
            tuple(rows[0][:-1]) != (RESIDENT + "-reply", "1", request[0], *request[2:7])):
        raise RuntimeError("The package handoff receipt did not match its Journal and host")
    status = rows[0][-1]
    if request[6] == "transfer":
        if len(request) != 11 or len(rows) != 2 or len(rows[1]) != 6 or tuple(rows[1][:4]) != request[7:]:
            raise RuntimeError("The package handoff receipt did not match the confirmed recipient and row")
        if status == "transferred":
            return {"status": status, "item": _package(request[8], *rows[1][4:])}
        if rows[1][4:] != ["", ""]:
            raise RuntimeError("A refused package handoff cannot carry an inventory row")
    elif len(rows) != 1:
        raise RuntimeError("Unexpected package handoff payload")
    if status != "shown" and not re.fullmatch(r"(?:stock_missing_contact_handoff_|mutation_unverified_missing_contact_handoff_)[a-z_]+", status):
        raise RuntimeError("Invalid package handoff outcome")
    return {"status": status}


def parse(fields: list[str], game: dict) -> None:
    tag = fields[0]
    area = game.get("map")
    if (len(fields) != 5 or game.get("mode") != "host" or game.get("state") != "hosting"
            or area not in dig._HANDOFF_MAPS or fields[1] != area):
        raise ValueError("Invalid package handoff Journal scope")
    pawn = fields[2]
    leaf = area.rsplit("/", 1)[1]
    prefix = f"Player_FP_C {area}.{leaf}:PersistentLevel.Player_FP_C_"
    if not re.fullmatch(re.escape(prefix) + r"[0-9]{1,10}", pawn):
        raise ValueError("Invalid package handoff Journal pawn")
    if tag == JOURNAL_ROW:
        state, token = fields[3:]
        if (JOURNAL in game or state not in _PHASES or token != "-" and not party.REQUEST_ID.fullmatch(token)
                or token == "-" and state in ("choosing", "submitting")):
            raise ValueError("Invalid package handoff Journal state")
        game[JOURNAL] = dict(map=area, pawn=pawn, state=state, offer_id=None if token == "-" else token)
    else:
        token, recipient = fields[3:]
        view = game.get(JOURNAL, {})
        if (tag != INTENT_ROW or INTENT in game or not character_id(recipient) or recipient == "host"
                or (view.get("pawn"), view.get("state"), view.get("offer_id")) != (pawn, "submitting", token)):
            raise ValueError("Invalid package handoff Journal intent")
        game[INTENT] = dict(map=area, pawn=pawn, offer_id=token, character_id=recipient)


def _choices(host, view):
    package = host.party.get(dig.CUSTODY, {})
    guid = package.get("package_guid")
    if (package.get("state") != "owned" or package.get("owner", "host") != "host" or not valid_guid(guid)
            or host.party.get("native_quests", {}).get(MISSING_CONTACT.quest_id, {}).get("step") != 1):
        return None, ()
    scope = (host.control.generation, host.zone_epoch, view["map"], view["pawn"], guid)
    roles = host.roles()
    names = host.store.character_names(set(roles.values()) - {"host"})
    choices = []
    for role, character in roles.items():
        name = names.get(character)
        if not character_id(character) or character == "host" or not name:
            continue
        try:
            sender, recipient = dig._handoff_pawns(host, character)
        except party.RuleError:
            continue
        if sender["name"] == view["pawn"] and dig._handoff_near(sender, recipient):
            index = role.removeprefix("guest") or "1"
            choices.append((character, recipient["name"], f"{name} (Guest {index})"))
    return scope, tuple(choices)


@dataclass(frozen=True)
class Offer:
    token: str
    scope: tuple[str, ...]
    choices: tuple[tuple[str, str, str], ...]
    expires: float


async def _command(host, bridge, command, *arguments):
    snapshot = await bridge.command(command, *arguments, timeout=3)
    host.last_game, host.last_seen = snapshot, time.monotonic()
    return snapshot


class Journal:
    def __init__(self):
        self.offer: Offer | None = None
        self.reply: tuple[str, str] | None = None

    async def poll(self, host, bridge):
        view = host.last_game.get(JOURNAL)
        if (not view or host.stopping or host.transitioning or host.native_checkpoint_unsafe or host.party["wipe"]
                or view["pawn"] != host.last_game.get("pawns", {}).get("local", {}).get("name")):
            self.offer = self.reply = None
            return
        if time.monotonic() - host.last_seen > 1.5:
            return

        token = view["offer_id"]
        if view["state"] == "submitting":
            intent = host.last_game.get(INTENT)
            if not token or not intent or intent["offer_id"] != token:
                return
            if not self.reply or self.reply[0] != token:
                self.reply = (token, await self._submit(host, bridge, view, intent))
            if not host.stopping:
                with suppress(OSError, RuntimeError):
                    await _command(host, bridge, _RESULT, *self.reply)
            return

        self.reply = None
        if view["state"] not in ("idle", "choosing"):
            self.offer = None
            return
        scope, choices = _choices(host, view)
        if not choices:
            self.offer = None
            if token:
                with suppress(OSError, RuntimeError):
                    await _command(host, bridge, _CLEAR)
            return

        now = time.monotonic()
        same = self.offer is not None and (self.offer.scope, self.offer.choices) == (scope, choices)
        if same and token == self.offer.token and self.offer.expires - now > _LEASE / 2:
            return
        # A new native Journal or changed roster requires a fresh confirmation.
        keep_token = same and token == self.offer.token and now <= self.offer.expires
        offer = Offer(self.offer.token if keep_token else uuid.uuid4().hex, scope, choices, now + _LEASE)
        self.offer = offer
        arguments = tuple(field for character, _, label in choices for field in (character, label))
        with suppress(OSError, RuntimeError):
            await _command(host, bridge, _OFFER, offer.token, scope[-1], *arguments)

    async def _submit(self, host, bridge, view, intent):
        offer, self.offer = self.offer, None
        scope, current = _choices(host, view)
        selected = intent["character_id"]
        if (not offer or offer.token != intent["offer_id"] or offer.scope != scope or time.monotonic() > offer.expires
                or not any(row[0] == selected and row in current for row in offer.choices)):
            return "refused"
        try:
            await dig.handoff(host, bridge, selected, journal_intent=intent)
        except (OSError, RuntimeError, ValueError) as error:
            host.control.event("native_package_handoff_journal_refused", character_id=selected, reason=str(error))
            return "refused"
        return "transferred"


def _host_scope(host):
    game = host.last_game
    area = game.get("map")
    pawn = game.get("pawns", {}).get("local", {}).get("name")
    session, epoch, save = host.control.generation, host.zone_epoch, game.get("save_scope")
    if (game.get("state") != "hosting" or area not in dig._HANDOFF_MAPS or
            not _journal_pawn(area, pawn) or not all(map(_token, (session, epoch, save)))):
        return None
    return session, epoch, save, area, pawn


@dataclass(frozen=True)
class Transfer:
    offer: Offer
    character: str
    pawn: str

    @property
    def arguments(self):
        _, _, save, area, sender, visit, guid = self.offer.scope
        return save, area, sender, visit, "transfer", self.offer.token, guid, self.character, self.pawn


class ResidentJournal:
    def __init__(self):
        self.offer = None
        self.transfer = None
        self.reply = None
        self.delivery = None
        self.next_retry = 0.
        self.needs_readback = False
        self.labels = None

    @property
    def pending(self):
        return self.transfer is not None

    def _choices(self, host):
        roles = tuple((role, character) for role, character in host.roles().items()
                      if character != "host" and character_id(character))
        if not self.labels or self.labels[0] != roles:
            names = host.store.character_names({character for _, character in roles})
            self.labels = roles, names
        names = self.labels[1]
        choices = []
        for role, character in roles:
            try:
                sender, recipient = dig._handoff_pawns(host, character)
            except party.RuleError:
                continue
            if not dig._handoff_near(sender, recipient):
                continue
            index = role.removeprefix("guest") or "1"
            name = "".join(ch for ch in names.get(character, "") if ch.isprintable()).strip()
            name = name.encode("utf-8")[:90].decode("utf-8", errors="ignore")
            label = f"{name} (Guest {index})" if name else f"Guest {index}"
            choices.append((character, recipient["name"], label))
        return tuple(choices)

    def frame(self, host, character, pawn):
        if not self.delivery:
            return None
        scope, frame = self.delivery
        if _host_scope(host) != scope:
            self.delivery = None
            return None
        owner = host.native_recipients().get(frame["character"])
        if owner and owner["connected"] and owner["pawn"] != frame["pawn"]:
            # A replacement pawn bootstraps from the retained native inventory.
            self.delivery = None
            return None
        return frame if (character, pawn) == (frame["character"], frame["pawn"]) else None

    def acknowledge(self, host, character, pawn, value):
        frame = self.frame(host, character, pawn)
        if frame and value == [pawn, frame["operation"]]:
            self.delivery = None

    async def poll(self, host, bridge):
        scope = _host_scope(host)
        if not scope or host.stopping or host.transitioning or host.native_checkpoint_unsafe:
            self.offer = self.reply = None
            if self.transfer and self.transfer.offer.scope[:5] != scope:
                self.transfer = None
                self.needs_readback = False
            return
        now = time.monotonic()
        if now - host.last_seen > 1.5 or now < self.next_retry:
            return
        game = host.last_game
        view = game.get(JOURNAL, {})
        visit = view.get("visit")
        save, area, pawn = scope[2:]
        if self.transfer and self.transfer.offer.scope[:5] != scope:
            self.transfer = None
            self.needs_readback = False
        if self.transfer:
            await self._settle(host, bridge, scope)
        if self.transfer or host.party.get("wipe") or not visit or (view.get("map"), view.get("pawn")) != (area, pawn):
            if not visit:
                self.offer = self.reply = None
                self.labels = None
            return

        base = save, area, pawn, visit
        phase, token = view["state"], view["offer_id"]
        if phase == "submitting":
            if self.reply is None or self.reply[:2] != (visit, token):
                intent = game.get(INTENT, {})
                if (intent.get("map"), intent.get("pawn"), intent.get("visit"), intent.get("offer_id")) != (
                        area, pawn, visit, token):
                    return
                offer = self.offer
                selected = intent["character_id"]
                eligible = (offer and offer.token == token and offer.scope == (*scope, visit, view.get("guid"))
                            and now <= offer.expires and not self.delivery)
                row = next((row for row in self._choices(host) if row[0] == selected and row in offer.choices), None) if eligible else None
                if row:
                    self.transfer = Transfer(offer, selected, row[1])
                    await self._settle(host, bridge, scope)
                else:
                    self.reply = visit, token, "refused"
            if self.reply and self.reply[:2] == (visit, token):
                with suppress(OSError, RuntimeError, ValueError):
                    await bridge.command(RESIDENT, *base, "result", token, self.reply[2],
                                         timeout=.35, update_status=False, skip_if_busy=True)
            return

        self.reply = None
        if phase not in ("idle", "choosing"):
            self.offer = None
            return
        guid = view.get("guid")
        choices = self._choices(host) if guid and not self.delivery else ()
        if not choices:
            self.offer = None
            if token:
                with suppress(OSError, RuntimeError, ValueError):
                    await bridge.command(RESIDENT, *base, "clear", timeout=.35, update_status=False, skip_if_busy=True)
            return
        current_scope = (*scope, visit, guid)
        same = self.offer is not None and (self.offer.scope, self.offer.choices) == (current_scope, choices)
        if same and token == self.offer.token and self.offer.expires - now > _LEASE / 2:
            return
        offer = Offer(self.offer.token if same and now <= self.offer.expires else uuid.uuid4().hex,
                      current_scope, choices, now + _LEASE)
        arguments = tuple(field for row in choices for field in row)
        try:
            await bridge.command(RESIDENT, *base, "offer", offer.token, guid, *arguments,
                                 timeout=.35, update_status=False, skip_if_busy=True)
        except (OSError, RuntimeError, ValueError):
            self.offer = offer
            self.next_retry = now + .25
        else:
            self.offer = offer

    async def _settle(self, host, bridge, scope):
        transfer = self.transfer
        _, _, _, _, _, visit, guid = transfer.offer.scope
        character, pawn = transfer.character, transfer.pawn
        try:
            if not self.needs_readback:
                if not await native_inventory.retain_guest_save(host, bridge, character, pawn, timeout=.5):
                    raise party.RuleError("stock_missing_contact_handoff_retention_unavailable")
                if _host_scope(host) != scope or not any(
                        row[:2] == (character, pawn) and row in transfer.offer.choices for row in self._choices(host)):
                    raise party.RuleError("stock_missing_contact_handoff_recipient_changed")
            self.needs_readback = True
            result = await bridge.command(RESIDENT, *transfer.arguments, timeout=.65,
                                          update_status=False, skip_if_busy=True)
        except (OSError, RuntimeError, ValueError) as error:
            if self.needs_readback:
                self.next_retry = time.monotonic() + .5
                return
            host.control.event("native_package_handoff_journal_refused", character_id=character, reason=str(error))
            result = {"status": "refused"}
        status = result["status"]
        self.needs_readback = False
        self.transfer = self.offer = None
        if status == "transferred":
            item = result["item"]
            custody = host.party.get(dig.CUSTODY, {})
            if (custody.get("state"), custody.get("owner", "host"), custody.get("package_guid")) == ("owned", "host", guid):
                custody["owner"] = character
            host.pending_host_save = True
            session, epoch, _, area, _ = scope
            if _host_scope(host) == scope:
                self.delivery = scope, dict(session=session, epoch=epoch, map=area, character=character, pawn=pawn,
                                            operation=transfer.offer.token, item=item)
        else:
            host.control.event("native_package_handoff_journal_refused", character_id=character, reason=status)
        self.reply = visit, transfer.offer.token, "transferred" if status == "transferred" else "refused"


class GuestDelivery:
    def __init__(self):
        self.applied = None
        self.retry = None

    def acknowledge(self, client):
        if self.applied is None:
            return None
        binding, operation = self.applied
        scope = binding[0]
        frame = client.gameplay.get(FRAME)
        if (projection_binding(client, scope) == binding
                and isinstance(frame, dict) and frame.get("operation") == operation):
            return [scope[-1], operation]
        return None

    async def poll(self, client, active):
        if not active or time.monotonic() - client.gameplay_seen >= 3:
            return
        scope = client.stock_interaction_scope()
        binding = projection_binding(client, scope)
        frame = client.gameplay.get(FRAME)
        if binding is None or not _token(binding[1]) or not isinstance(frame, dict):
            return
        session, epoch, area, pawn = scope
        save = binding[1]
        operation, item = frame.get("operation"), frame.get("item")
        delivery = binding, operation
        if (tuple(frame.get(key) for key in ("session", "epoch", "map", "pawn", "character")) !=
                (session, epoch, area, pawn, client.invite.get("character_id")) or not _token(operation)
                or not isinstance(item, dict) or self.applied == delivery
                or (self.retry and self.retry[0] == delivery and time.monotonic() < self.retry[1])):
            return
        try:
            row = _package(item.get("guid"), item.get("class_path"), item.get("text"))
            await client.bridge.command(native_shop_view.PROJECT_ITEM, session, epoch, area, save, pawn, "receive",
                                        row["guid"], row["class_path"], "1", "0", row["text"],
                                        timeout=.75, update_status=False, skip_if_busy=True)
        except (OSError, RuntimeError, ValueError):
            self.retry = delivery, time.monotonic() + .5
            return
        if projection_binding(client, scope) == binding:
            self.applied = delivery


async def fixture(host, bridge, operation):
    if getattr(host, "resident_native_host", False):
        scope = _host_scope(host)
        if not host.fixtures or not scope or not isinstance(operation, str) or operation not in _FIXTURES:
            raise party.RuleError("native_package_handoff_journal_fixture_unavailable")
        result = await bridge.command(RESIDENT, *scope[2:], "-", "fixture", operation, timeout=3, update_status=False)
        if result != {"status": "shown"}:
            raise party.RuleError(result["status"])
        return {"native_package_handoff_journal_fixture": operation}
    if (not host.fixtures or not host.native_host_dig_live or not isinstance(operation, str) or operation not in _FIXTURES
            or host.last_game.get("state") != "hosting" or host.last_game.get("map") not in dig._HANDOFF_MAPS):
        raise party.RuleError("native_package_handoff_journal_fixture_unavailable")
    await _command(host, bridge, "native-host-invite-fixture", operation)
    return {"native_package_handoff_journal_fixture": operation}
