"""Reuse acknowledged gameplay sections across successive control snapshots."""

from collections import OrderedDict
from copy import deepcopy
from dataclasses import dataclass
import re
import uuid

try:
    from _silverfish_snapshot_compare_v1 import same_value as _native_same_value
except ImportError:
    _native_same_value = None

try:
    from _silverfish_snapshot_compare_v1 import copy_frame as _native_copy_frame, difference as _native_difference
except ImportError:
    _native_copy_frame = _native_difference = None

try:
    from _silverfish_snapshot_compare_v1 import valid_patch as _native_valid_patch
except ImportError:
    _native_valid_patch = None

try:
    from _silverfish_snapshot_compare_v1 import roster_members as _native_roster_members
except ImportError:
    _native_roster_members = None

try:
    from _silverfish_snapshot_compare_v1 import restore_roster as _native_restore_roster
except ImportError:
    _native_restore_roster = None

try:
    from _silverfish_snapshot_compare_v1 import roster_delta as _native_roster_delta
except ImportError:
    _native_roster_delta = None


BASE = "gameplay_base"
REVISION = "gameplay_revision"
DELTA = "gameplay_delta"
ROW_UPDATES = "gameplay_row_updates"
WORLD_UPDATES = "gameplay_world_updates"
PLACEMENT_UPDATES = "gameplay_placement_updates"
DROP_UPDATES = "gameplay_resident_drop_updates"
FIELD_UPDATES = "gameplay_field_updates"
SCENE_FIELD_UPDATES = "gameplay_scene_field_updates"
SCENE_FIELD_LEVEL = 2
COMPACT_DELTAS = "gameplay_compact_deltas"
COMPACT_DELTA_LEVEL = 3
JOURNAL_ROW_UPDATES = "gameplay_journal_row_updates"
JOURNAL_ROW_LEVEL = 4
ROSTER_UPDATES = "gameplay_roster_updates"
ROSTER_LEVEL = 5
HEALTH_SEQUENCE_UPDATES = "gameplay_health_sequence_updates"
HEALTH_SEQUENCE_LEVEL = 6
PLACED_PICKUP_UPDATES = "gameplay_placed_pickup_updates"
PLACED_PICKUP_LEVEL = 7
CRATE_ITEM_UPDATES = "gameplay_crate_item_updates"
CRATE_ITEM_LEVEL = 8
DEVICE_STATE_UPDATES = "gameplay_device_state_updates"
DEVICE_STATE_LEVEL = 9
HEALTH_SEQUENCE = "health_seq"
JOURNAL_ROW_CHANGES = "native_stock_quest_journal_rows"
ROW_CHANGES = "rows"
ITEM_CHANGES = "item_changes"
DEVICE_CHANGES = "device_changes"
FIELD_CHANGES = "fields"
ROSTER_CHANGES = "rosters"
WORLD_SECTION = "host_world"
_HEALTH_SECTION = "native_guest_health"
_PLACEMENT_SECTION = "native_authored_quest_placements"
_DROP_SECTION = "native_guest_stack_drops"
_PICKUP_SECTION = "native_resident_placed_pickups"
_CRATE_SECTION = "native_loot_rolls"
_SWITCH_SECTION = "native_stock_switches"
_FIXED_SECTION = "native_fixed_explosives"
_CRATE_ITEM_IDENTITY = {"guid", "class_path"}
_PICKUP_FIELDS = {
    "native_placed_pickup_items": (_PICKUP_SECTION, "items"),
    "native_placed_pickup_replenished": (_PICKUP_SECTION, "replenished"),
}
_PICKUP_TABLES = {"items", "replenished"}
_TOKEN = re.compile(r"[0-9a-f]{32}")
_MAX_PEERS = 16
_DELTA_CAPABILITIES = (ROW_UPDATES, WORLD_UPDATES, PLACEMENT_UPDATES, DROP_UPDATES, FIELD_UPDATES)
_TABLES = {
    WORLD_SECTION: None,
    _PLACEMENT_SECTION: "items",
    _DROP_SECTION: None,
    _PICKUP_SECTION: None,
    _CRATE_SECTION: None,
    "native_stock_enemy_loot": None,
    "native_stock_doors": "doors",
    _SWITCH_SECTION: "switches",
    "native_explosive_canisters": "props",
    _FIXED_SECTION: "props",
}
_SEQUENCED_TABLES = {"native_stock_doors", _SWITCH_SECTION}
_DEVICE_STATE_FIELDS = {_SWITCH_SECTION: "retired", _FIXED_SECTION: "burning"}
_SCENE_FIELD = "native_scene"
_JOURNAL_FIELD = "native_stock_quest_journal"
_FIELD_PATHS = {
    _HEALTH_SECTION: (_HEALTH_SECTION, None),
    "native_world_view": (WORLD_SECTION, "native_world_view"),
    _SCENE_FIELD: (WORLD_SECTION, _SCENE_FIELD),
    JOURNAL_ROW_CHANGES: (WORLD_SECTION, _JOURNAL_FIELD),
    **_PICKUP_FIELDS,
}
_ROSTER_SECTIONS = {
    "native_destructible_roster": None,
    "native_destructible_overflow": None,
    # False splits at the last colon. True splits at the first.
    "native_resident_electrodes": False,
    "native_mobile_canisters": False,
    "native_acid_pools": True,
}
_MAX_ROSTER_ROWS = 512
_MAX_ROSTER_ROW_LENGTH = 384


def _revision(value: object) -> bool:
    return isinstance(value, str) and _TOKEN.fullmatch(value) is not None


def _scope(reply: dict) -> tuple:
    return tuple(reply.get(key) for key in ("zone_epoch", "zone", "viewer_role", "travel_in_progress"))


def _python_same_value(first, second) -> bool:
    if first is second:
        return True
    if type(first) is not type(second):
        return False
    if isinstance(first, dict):
        return first.keys() == second.keys() and all(_python_same_value(value, second[key])
                                                     for key, value in first.items())
    if isinstance(first, (list, tuple)):
        return len(first) == len(second) and all(_python_same_value(a, b) for a, b in zip(first, second))
    return first == second


def _same_value(first, second) -> bool:
    if _native_same_value is not None:
        same = _native_same_value(first, second)
        if same is not None:
            return same
    return _python_same_value(first, second)


def _python_copy_frame(value):
    """Detach mutable wire containers without copying immutable leaves."""
    kind = type(value)
    if kind is dict:
        return {key: _python_copy_frame(child) for key, child in value.items()}
    if kind is list:
        return [_python_copy_frame(child) for child in value]
    if kind is tuple:
        return tuple(_python_copy_frame(child) for child in value)
    if kind in (str, int, float, bool) or value is None:
        return value
    return deepcopy(value)


def _copy_frame(value):
    if _native_copy_frame is not None:
        result = _native_copy_frame(value)
        if result is not None:
            return result
    return _python_copy_frame(value)


def _difference(before: dict, after: dict) -> tuple[dict, list[str]]:
    if _native_difference is not None:
        result = _native_difference(before, after)
        if result is not None:
            return result
    return ({key: value for key, value in after.items() if key not in before or not _same_value(before[key], value)},
            sorted(before.keys() - after.keys()))


def _table(section, field):
    if isinstance(section, dict):
        rows = section if field is None else section.get(field)
        if isinstance(rows, dict):
            return rows
    return None


def _crate_item_patch(before, after):
    if not isinstance(before, dict) or not isinstance(after, dict) or before.keys() != after.keys():
        return None
    old, new = before.get("items"), after.get("items")
    if (not isinstance(old, list) or not isinstance(new, list) or len(old) != len(new)
            or not old or not all(_same_value(before[key], after[key]) for key in before.keys() - {"items"})):
        return None
    patch = []
    for index, (previous, current) in enumerate(zip(old, new)):
        if not isinstance(previous, dict) or not isinstance(current, dict):
            return None
        changed, removed = _difference(previous, current)
        if _CRATE_ITEM_IDENTITY & (changed.keys() | set(removed)):
            return None
        if changed or removed:
            patch.append([index, changed, removed])
            if len(patch) > max(1, len(new) // 2):
                return None
    return patch or None


def _row_patch(section, before, after, *, crate_updates=False, device_updates=False):
    field = _TABLES[section]
    old, new = _table(before, field), _table(after, field)
    if old is None or new is None:
        return None
    metadata = {}
    state_field = _DEVICE_STATE_FIELDS.get(section) if device_updates else None
    state_changes = state_rows = 0
    if field is not None:
        if before.keys() - {state_field} != after.keys() - {state_field}:
            return None
        for key in after.keys() - {field, state_field}:
            if _same_value(before[key], after[key]):
                continue
            if key != "sequence" or section not in _SEQUENCED_TABLES or not _sequence(after[key]):
                return None
            metadata[key] = after[key]
    if state_field is not None and (state_field in before or state_field in after):
        old_states, new_states = before.get(state_field, {}), after.get(state_field, {})
        # The stock frames omit an empty state map. Preserve other shapes in a full frame.
        if (type(old_states) is not dict or type(new_states) is not dict
                or state_field in before and not old_states or state_field in after and not new_states):
            return None
        state_rows = len(new_states)
        if not _same_value(old_states, new_states):
            updated, deleted = _difference(old_states, new_states)
            state_changes = len(updated) + len(deleted)
            metadata[DEVICE_CHANGES] = {"changed": updated, "removed": deleted}
    changed, removed = _difference(old, new)
    items = {}
    if crate_updates and section == _CRATE_SECTION:
        for crate in changed.keys() & old.keys():
            if patch := _crate_item_patch(old[crate], changed[crate]):
                items[crate] = patch
                del changed[crate]
    count = len(changed) + len(removed) + state_changes
    total = len(new) + state_rows
    if items:
        return {"changed": changed, "removed": removed, ITEM_CHANGES: items}
    if metadata and not count or 0 < count <= total // 2 and total >= 4:
        return {"changed": changed, "removed": removed, **metadata}
    return None


def _sequence(value):
    return type(value) is int and 0 <= value < 2**53


def _health_sequence_only(old, current):
    if (type(old) is not dict or type(current) is not dict
            or not _sequence(old.get("sequence")) or not _sequence(current.get("sequence"))):
        return None
    changed, removed = _difference(old, current)
    if not removed and changed.keys() == {"sequence"}:
        return changed["sequence"]
    return None


def _valid_patch(previous: dict, changed, removed) -> bool:
    if _native_valid_patch is not None:
        result = _native_valid_patch(previous, changed, removed)
        if result is not None:
            return result
    return (isinstance(changed, dict) and isinstance(removed, list)
            and all(isinstance(key, str) for key in changed)
            and all(isinstance(key, str) for key in removed)
            and len(removed) == len(set(removed))
            and set(removed) <= previous.keys() - changed.keys())


def _apply(previous: dict, changed: dict, removed: list[str]) -> dict:
    updated = previous.copy()
    for key in removed:
        updated.pop(key)
    updated.update(changed)
    return updated


def _apply_rows(gameplay: dict, sections: dict) -> None:
    for section, patch in sections.items():
        field = _TABLES[section]
        previous = gameplay[section]
        updated = _apply(_table(previous, field), patch["changed"], patch["removed"])
        for crate, changes in patch.get(ITEM_CHANGES, {}).items():
            roll = updated[crate]
            items = roll["items"].copy()
            for index, changed, removed in changes:
                items[index] = _apply(items[index], changed, removed)
            updated[crate] = {**roll, "items": items}
        if field is None:
            gameplay[section] = updated
        else:
            frame = {**previous, field: updated}
            if "sequence" in patch:
                frame["sequence"] = patch["sequence"]
            if DEVICE_CHANGES in patch:
                state_field = _DEVICE_STATE_FIELDS[section]
                state = patch[DEVICE_CHANGES]
                states = _apply(previous.get(state_field, {}), state["changed"], state["removed"])
                if states:
                    frame[state_field] = states
                else:
                    frame.pop(state_field, None)
            gameplay[section] = frame


def _valid_device_updates(section, previous, patch):
    field = _DEVICE_STATE_FIELDS.get(section)
    if field is None or type(patch) is not dict or patch.keys() != {"changed", "removed"}:
        return False
    states = previous.get(field, {})
    changed, removed = patch["changed"], patch["removed"]
    if type(states) is not dict or not _valid_patch(states, changed, removed):
        return False
    if section == _SWITCH_SECTION:
        return all(_sequence(version) and version > 0 for version in changed.values())
    return all(type(burning) is bool for burning in changed.values())


def _valid_crate_item_updates(table, rows):
    updates = rows[ITEM_CHANGES]
    if (not isinstance(updates, dict) or not updates
            or not updates.keys() <= table.keys() - rows["changed"].keys() - set(rows["removed"])):
        return False
    for crate, changes in updates.items():
        roll = table[crate]
        items = roll.get("items") if isinstance(roll, dict) else None
        if not isinstance(items, list) or not isinstance(changes, list) or not 0 < len(changes) <= max(1, len(items) // 2):
            return False
        last = -1
        for edit in changes:
            if not isinstance(edit, list) or len(edit) != 3:
                return False
            index, changed, removed = edit
            if (type(index) is not int or not last < index < len(items) or not isinstance(items[index], dict)
                    or not _valid_patch(items[index], changed, removed)
                    or _CRATE_ITEM_IDENTITY & (changed.keys() | set(removed)) or not (changed or removed)):
                return False
            last = index
    return True


def _pickup_visit(frame, scope):
    return (isinstance(frame, dict) and frame.keys() - _PICKUP_TABLES == {"session", "epoch", "map"}
            and isinstance(frame.get("items"), dict) and _revision(frame["session"])
            and ("replenished" not in frame or isinstance(frame["replenished"], dict))
            and (frame["epoch"], frame["map"]) == scope[:2])


def _extract_fields(old, changed, rows, *, scene_updates, journal_updates, pickup_updates):
    patches = {}
    for key, (section, field) in _FIELD_PATHS.items():
        if (key == _SCENE_FIELD and not scene_updates or key == JOURNAL_ROW_CHANGES and not journal_updates
                or key in _PICKUP_FIELDS and not pickup_updates):
            continue
        if section not in old or (section not in changed and section not in rows):
            continue
        source = rows[section]["changed"] if section in rows else changed
        source_key = field if section in rows else section
        before = _table(old[section], field)
        after = source.get(source_key) if section in rows else _table(source.get(source_key), field)
        journal = None
        if key == JOURNAL_ROW_CHANGES:
            journal = before, after
            before, after = _table(before, "rows"), _table(after, "rows")
        if not isinstance(before, dict) or not isinstance(after, dict) or len(after) < 6:
            continue
        updates, removed = _difference(before, after)
        if len(updates) + len(removed) > len(after) // 2:
            continue
        patch = {"changed": updates, "removed": removed}
        if journal:
            previous_metadata, current_metadata = ({name: value for name, value in view.items() if name != "rows"}
                                                   for view in journal)
            changed_metadata, removed_metadata = _difference(previous_metadata, current_metadata)
            if changed_metadata or removed_metadata:
                patch["journal"] = {"changed": changed_metadata, "removed": removed_metadata}
        if not updates and not removed and "journal" not in patch:
            continue
        if field is not None and section not in rows:
            # Keep the rest of the world section if it changed in the same reply.
            siblings, retired = _difference(old[section], changed[section])
            del siblings[field]
            if siblings or retired:
                rows[section] = {"changed": siblings, "removed": retired}
        del source[source_key]
        patches[key] = patch
        if section in rows and not rows[section]["changed"] and not rows[section]["removed"]:
            del rows[section]
    return patches


def _apply_fields(gameplay: dict, fields: dict) -> None:
    for key, patch in fields.items():
        if key == JOURNAL_ROW_CHANGES:
            world = gameplay[WORLD_SECTION]
            journal = world[_JOURNAL_FIELD]
            quests = journal["rows"]
            if patch["changed"] or patch["removed"]:
                quests = _apply(quests, patch["changed"], patch["removed"])
            if metadata := patch.get("journal"):
                journal = _apply(journal, metadata["changed"], metadata["removed"])
            gameplay[WORLD_SECTION] = {**world, _JOURNAL_FIELD: {**journal, "rows": quests}}
            continue
        section, field = _FIELD_PATHS[key]
        previous = gameplay[section]
        updated = _apply(_table(previous, field), patch["changed"], patch["removed"])
        gameplay[section] = updated if field is None else {**previous, field: updated}


def _roster_members(rows, section):
    split = _ROSTER_SECTIONS[section]
    if _native_roster_members is not None:
        return _native_roster_members(rows, split)
    if type(rows) is not list or len(rows) > _MAX_ROSTER_ROWS:
        return None
    members = {}
    previous = ""
    for row in rows:
        if type(row) is not str or not 0 < len(row) <= _MAX_ROSTER_ROW_LENGTH:
            return None
        if split is True:
            identity, separator, mode = row.partition(":")
        elif split is False:
            identity, separator, mode = row.rpartition(":")
        else:
            identity, separator, mode = row, ":", row
        if not separator or not mode or identity <= previous:
            return None
        previous = identity
        members[identity] = row
    return members


def _roster_delta_rows(before, after, section):
    if _native_roster_delta is not None:
        delta = _native_roster_delta(before, after, _ROSTER_SECTIONS[section])
        if delta is not NotImplemented:
            return delta
    previous, current = _roster_members(before, section), _roster_members(after, section)
    if previous is None or current is None:
        return None
    updates, removed = _difference(previous, current)
    return list(updates.values()), removed


def _extract_rosters(old, changed, scope):
    patches = {}
    for section in sorted(changed.keys() & old.keys() & _ROSTER_SECTIONS.keys()):
        before, after = old[section], changed[section]
        if (not isinstance(before, dict) or not isinstance(after, dict)
                or before.keys() != after.keys() or after.keys() != {"map", "epoch", "actors"}
                or (before["epoch"], before["map"]) != scope[:2]
                or (after["epoch"], after["map"]) != scope[:2]
                or not isinstance(after["actors"], list) or len(after["actors"]) < 8):
            continue
        delta = _roster_delta_rows(before["actors"], after["actors"], section)
        if delta is None:
            continue
        updates, removed = delta
        if 0 < len(updates) + len(removed) <= len(after["actors"]) // 2:
            patches[section] = {"changed": updates, "removed": removed}
            del changed[section]
    return patches


def _restore_roster_rows(previous, changed, removed, section):
    if _native_restore_roster is not None:
        rows = _native_restore_roster(previous, changed, removed, _ROSTER_SECTIONS[section])
        if rows is not NotImplemented:
            return rows
    before = _roster_members(previous, section)
    updates = _roster_members(changed, section)
    if (before is None or updates is None or type(removed) is not list or len(removed) > _MAX_ROSTER_ROWS
            or not _valid_patch(before, updates, removed)):
        return None
    updated = _apply(before, updates, removed)
    if len(updated) > _MAX_ROSTER_ROWS:
        return None
    return [updated[key] for key in sorted(updated)]


def _restore_rosters(base, patches, scope):
    restored = {}
    for section, patch in patches.items():
        previous = base[section]
        if (not isinstance(previous, dict) or previous.keys() != {"map", "epoch", "actors"}
                or (previous["epoch"], previous["map"]) != scope[:2]
                or not isinstance(patch, dict) or patch.keys() != {"changed", "removed"}):
            return None
        actors = _restore_roster_rows(previous["actors"], patch["changed"], patch["removed"], section)
        if actors is None:
            return None
        restored[section] = {**previous, "actors": actors}
    return restored


@dataclass(frozen=True)
class _Snapshot:
    revision: str
    scope: tuple
    gameplay: dict


class HostSnapshots:
    def __init__(self):
        self._peers: OrderedDict[tuple[str, str], tuple[_Snapshot, ...]] = OrderedDict()
        self._revision_prefix = uuid.uuid4().hex[:24]
        self._revision_serial = 0

    def encode(self, guest: str, character: str, base: object, reply: dict, *,
               row_updates=False, world_updates=False, placement_updates=False, drop_updates=False,
               field_updates=False) -> dict:
        valid_base = base == "" or _revision(base)
        device_updates = valid_base and type(field_updates) is int and field_updates == DEVICE_STATE_LEVEL
        crate_updates = device_updates or valid_base and type(field_updates) is int and field_updates == CRATE_ITEM_LEVEL
        placed_pickup_updates = (crate_updates
                                 or valid_base and type(field_updates) is int and field_updates == PLACED_PICKUP_LEVEL)
        health_sequence_updates = (placed_pickup_updates
                                   or valid_base and type(field_updates) is int and field_updates == HEALTH_SEQUENCE_LEVEL)
        roster_updates = health_sequence_updates or valid_base and type(field_updates) is int and field_updates == ROSTER_LEVEL
        journal_updates = roster_updates or valid_base and type(field_updates) is int and field_updates == JOURNAL_ROW_LEVEL
        compact = journal_updates or valid_base and type(field_updates) is int and field_updates == COMPACT_DELTA_LEVEL
        if not compact:
            reply.update(dict.fromkeys(_DELTA_CAPABILITIES, True))
        if not valid_base:
            # Advertise support without keeping a baseline for a legacy guest.
            reply[REVISION] = ""
            return reply
        if compact:
            row_updates = world_updates = placement_updates = drop_updates = True
        current = reply["gameplay"]
        scope = _scope(reply)
        key = guest, character
        history = self._peers.get(key, ())
        previous = next((snapshot for snapshot in history
                         if snapshot.revision == base and snapshot.scope == scope), None)
        offered = history[0] if history and history[0] is not previous and history[0].scope == scope else None
        latest = cached = None
        if previous:
            old = previous.gameplay
            changed, removed = _difference(old, current)
            health_sequence = None
            if health_sequence_updates and _HEALTH_SECTION in changed:
                health_sequence = _health_sequence_only(old.get(_HEALTH_SECTION), changed[_HEALTH_SECTION])
                if health_sequence is not None:
                    del changed[_HEALTH_SECTION]
            if not changed and not removed:
                # Refresh the envelope without creating a second baseline for the same gameplay.
                reply[BASE] = reply[REVISION] = previous.revision
                reply[DELTA] = {"changed": changed, "removed": removed}
                if health_sequence is not None:
                    reply[HEALTH_SEQUENCE] = health_sequence
                del reply["gameplay"]
                self._peers.move_to_end(key)
                return reply
            old_pickups, current_pickups = old.get(_PICKUP_SECTION), changed.get(_PICKUP_SECTION)
            pickup_updates = (placed_pickup_updates and _pickup_visit(old_pickups, scope)
                              and _pickup_visit(current_pickups, scope)
                              and old_pickups["session"] == current_pickups["session"])
            rows = {}
            if row_updates:
                for section in sorted(changed.keys() & old.keys() & _TABLES.keys()):
                    if section == WORLD_SECTION and not world_updates:
                        continue
                    if section == _PLACEMENT_SECTION and not placement_updates:
                        continue
                    if section == _DROP_SECTION and not drop_updates:
                        continue
                    if section == _PICKUP_SECTION and not pickup_updates:
                        continue
                    if patch := _row_patch(section, old[section], changed[section], crate_updates=crate_updates,
                                           device_updates=device_updates):
                        rows[section] = patch
                        del changed[section]
            scene_updates = compact or type(field_updates) is int and field_updates == SCENE_FIELD_LEVEL
            fields = {}
            if row_updates and world_updates and (field_updates is True or scene_updates):
                fields = _extract_fields(old, changed, rows, scene_updates=scene_updates,
                                         journal_updates=journal_updates, pickup_updates=pickup_updates)
            rosters = _extract_rosters(old, changed, scope) if roster_updates else {}
            if rows or fields or rosters or len(changed) + len(removed) < len(current):
                # The health sample is displayed separately. Compare the baseline
                # that the guest reconstructs before retiring an in-flight revision.
                baseline = ({**current, _HEALTH_SECTION: old[_HEALTH_SECTION]}
                            if offered is not None and health_sequence is not None else current)
                if offered is not None and _same_value(offered.gameplay, baseline):
                    latest = offered
                else:
                    cached = _apply(old, _copy_frame(changed) if changed else changed, removed)
                    if rows:
                        _apply_rows(cached, _copy_frame(rows))
                    if fields:
                        _apply_fields(cached, _copy_frame(fields))
                    if rosters:
                        cached.update(_copy_frame({section: current[section] for section in rosters}))
                reply[BASE] = previous.revision
                reply[DELTA] = {"changed": changed, "removed": removed}
                if health_sequence is not None:
                    reply[HEALTH_SEQUENCE] = health_sequence
                if rows:
                    reply[DELTA][ROW_CHANGES] = rows
                if fields:
                    reply[DELTA][FIELD_CHANGES] = fields
                if rosters:
                    reply[DELTA][ROSTER_CHANGES] = rosters
                del reply["gameplay"]
        if "gameplay" in reply:
            if offered is not None and _same_value(offered.gameplay, current):
                latest = offered
            # Extended field support is anchored to a full baseline. The legacy
            # boolean and field paths stay available for earlier peers.
            if compact:
                reply.update(dict.fromkeys(_DELTA_CAPABILITIES, True))
            reply[SCENE_FIELD_UPDATES] = True
            reply[COMPACT_DELTAS] = True
            reply[JOURNAL_ROW_UPDATES] = True
            reply[ROSTER_UPDATES] = True
            reply[HEALTH_SEQUENCE_UPDATES] = True
            reply[PLACED_PICKUP_UPDATES] = True
            reply[CRATE_ITEM_UPDATES] = True
            reply[DEVICE_STATE_UPDATES] = True
        # Adjacent revisions share a random prefix so compressed deltas can
        # reuse the base token's bytes without changing the wire format.
        if latest is None:
            if self._revision_serial == 0xFFFFFFFF:
                self._revision_prefix = uuid.uuid4().hex[:24]
                self._revision_serial = 0
            self._revision_serial += 1
            revision = f"{self._revision_prefix}{self._revision_serial:08x}"
            latest = _Snapshot(revision, scope, _copy_frame(current) if cached is None else cached)
        reply[REVISION] = latest.revision
        # Interactions can cancel an in-flight reply. Keep the acknowledged
        # base available until the guest confirms a newer one.
        self._peers[key] = (latest, previous) if previous else (latest,)
        self._peers.move_to_end(key)
        if len(self._peers) > _MAX_PEERS:
            self._peers.popitem(last=False)
        return reply


class ClientSnapshots:
    def __init__(self):
        self.clear()

    def clear(self) -> None:
        self.base: str | None = None
        self._confirmed: _Snapshot | None = None
        self.row_updates = False
        self.world_updates = False
        self.placement_updates = False
        self.drop_updates = False
        self.field_updates = False
        self.scene_field_updates = False
        self.compact_deltas = False
        self.journal_row_updates = False
        self.roster_updates = False
        self.health_sequence_updates = False
        self.placed_pickup_updates = False
        self.crate_item_updates = False
        self.device_state_updates = False

    def _read_capabilities(self, reply, *, delta=False):
        if delta and self.compact_deltas and not any(key in reply for key in _DELTA_CAPABILITIES):
            # Scope and acknowledged revision were already verified by _delta.
            return
        self.row_updates = reply.get(ROW_UPDATES) is True
        self.world_updates = self.row_updates and reply.get(WORLD_UPDATES) is True
        self.placement_updates = self.row_updates and reply.get(PLACEMENT_UPDATES) is True
        self.drop_updates = self.row_updates and reply.get(DROP_UPDATES) is True
        self.field_updates = self.world_updates and reply.get(FIELD_UPDATES) is True
        self.scene_field_updates = self.field_updates and (
            self.scene_field_updates if delta else reply.get(SCENE_FIELD_UPDATES) is True
        )
        self.compact_deltas = (
            not delta and self.scene_field_updates and self.placement_updates and self.drop_updates
            and reply.get(COMPACT_DELTAS) is True
        )
        self.journal_row_updates = self.compact_deltas and reply.get(JOURNAL_ROW_UPDATES) is True
        self.roster_updates = self.journal_row_updates and reply.get(ROSTER_UPDATES) is True
        self.health_sequence_updates = self.roster_updates and reply.get(HEALTH_SEQUENCE_UPDATES) is True
        self.placed_pickup_updates = self.health_sequence_updates and reply.get(PLACED_PICKUP_UPDATES) is True
        self.crate_item_updates = self.placed_pickup_updates and reply.get(CRATE_ITEM_UPDATES) is True
        self.device_state_updates = self.crate_item_updates and reply.get(DEVICE_STATE_UPDATES) is True

    def _delta(self, reply, scope, revision):
        previous = self._confirmed
        patch = reply[DELTA]
        if (not previous or previous.revision != reply.get(BASE) or previous.scope != scope
                or not _revision(revision) or "gameplay" in reply or not isinstance(patch, dict)):
            return None
        base = previous.gameplay
        changed, removed, sections = patch.get("changed"), patch.get("removed"), patch.get(ROW_CHANGES, {})
        fields = patch.get(FIELD_CHANGES, {})
        rosters = patch.get(ROSTER_CHANGES, {})
        if (not _valid_patch(base, changed, removed) or not isinstance(sections, dict)
                or not isinstance(fields, dict) or not isinstance(rosters, dict)):
            return None
        if HEALTH_SEQUENCE in reply:
            health = base.get(_HEALTH_SECTION)
            if (not self.health_sequence_updates or not _sequence(reply[HEALTH_SEQUENCE])
                    or type(health) is not dict or not _sequence(health.get("sequence"))
                    or _HEALTH_SECTION in changed or _HEALTH_SECTION in removed or _HEALTH_SECTION in fields):
                return None
        if sections and (not self.row_updates or not sections.keys() <= _TABLES.keys() & base.keys()
                         or WORLD_SECTION in sections and not self.world_updates
                         or _PLACEMENT_SECTION in sections and not self.placement_updates
                         or _DROP_SECTION in sections and not self.drop_updates
                         or sections.keys() & (changed.keys() | set(removed))):
            return None
        if (_PICKUP_SECTION in sections or fields.keys() & _PICKUP_FIELDS.keys()) and (
                not self.placed_pickup_updates or not _pickup_visit(base.get(_PICKUP_SECTION), scope)):
            return None
        for section, rows in sections.items():
            previous_section = base[section]
            table = _table(previous_section, _TABLES[section])
            if table is None or not isinstance(rows, dict) or not _valid_patch(table, rows.get("changed"), rows.get("removed")):
                return None
            if ITEM_CHANGES in rows and (section != _CRATE_SECTION or not self.crate_item_updates
                                         or not _valid_crate_item_updates(table, rows)):
                return None
            if DEVICE_CHANGES in rows and (not self.device_state_updates
                                           or not _valid_device_updates(section, previous_section, rows[DEVICE_CHANGES])):
                return None
            if section == _PICKUP_SECTION and (not rows["changed"].keys() <= _PICKUP_TABLES
                                               or not set(rows["removed"]) <= {"replenished"}
                                               or not all(isinstance(value, dict) for value in rows["changed"].values())):
                return None
            if "sequence" in rows and (section not in _SEQUENCED_TABLES or "sequence" not in previous_section
                                       or not _sequence(rows["sequence"])):
                return None
        if fields and (not self.field_updates or not fields.keys() <= _FIELD_PATHS.keys()
                       or _SCENE_FIELD in fields and not self.scene_field_updates
                       or JOURNAL_ROW_CHANGES in fields and not self.journal_row_updates):
            return None
        for key, update in fields.items():
            section, field = _FIELD_PATHS[key]
            table = _table(base.get(section), field)
            records = _table(table, "rows") if key == JOURNAL_ROW_CHANGES else table
            neighbors = sections.get(section, {})
            if (section in changed or section in removed or records is None or not isinstance(update, dict)
                    or field in neighbors.get("changed", {}) or field in neighbors.get("removed", [])
                    or not _valid_patch(records, update.get("changed"), update.get("removed"))):
                return None
            if key == JOURNAL_ROW_CHANGES and "journal" in update:
                metadata = update["journal"]
                if (not isinstance(metadata, dict)
                        or not _valid_patch(table, metadata.get("changed"), metadata.get("removed"))
                        or "rows" in metadata["changed"] or "rows" in metadata["removed"]):
                    return None
        restored = {}
        if rosters:
            if (not self.roster_updates or not rosters.keys() <= _ROSTER_SECTIONS.keys() & base.keys()
                    or rosters.keys() & (changed.keys() | set(removed))
                    or (restored := _restore_rosters(base, rosters, scope)) is None):
                return None
        if not changed and not removed and not sections and not fields and not restored:
            return base
        gameplay = _apply(base, changed, removed)
        _apply_rows(gameplay, sections)
        _apply_fields(gameplay, fields)
        gameplay.update(restored)
        return gameplay

    def read_only_section(self, section: str, fallback=None):
        """Borrow an acknowledged section for projection without editing the baseline."""
        return self._confirmed.gameplay.get(section) if self._confirmed else fallback

    def read(self, reply: dict, *, projection_only=()) -> dict:
        revision = reply.get(REVISION)
        scope = _scope(reply)
        if DELTA in reply:
            gameplay = self._delta(reply, scope, revision)
            if gameplay is None:
                self.clear()
                raise RuntimeError("The gameplay snapshot delta has no matching baseline")
        else:
            gameplay = reply.get("gameplay")
            if not isinstance(gameplay, dict) or HEALTH_SEQUENCE in reply:
                self.clear()
                raise RuntimeError("The gameplay snapshot is unavailable")

        if _revision(revision):
            self._confirmed = _Snapshot(revision, scope, gameplay)
            self.base = revision
            self._read_capabilities(reply, delta=DELTA in reply)
            # Local optimistic actions can edit the displayed view. Projection-only
            # sections stay in the confirmed snapshot and are read via read_only_section.
            if projection_only:
                gameplay = {key: value for key, value in gameplay.items() if key not in projection_only}
            displayed = _copy_frame(gameplay)
            # Keep the acknowledged baseline intact when a reply advances only the sample.
            if HEALTH_SEQUENCE in reply:
                displayed[_HEALTH_SECTION]["sequence"] = reply[HEALTH_SEQUENCE]
            return displayed
        self.clear()
        if revision == "":
            self.base = ""
            self._read_capabilities(reply)
        return gameplay
