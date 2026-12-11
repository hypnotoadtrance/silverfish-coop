import asyncio
from collections import deque
import time
from types import SimpleNamespace
import unittest
from unittest.mock import AsyncMock, Mock, patch
import uuid

from tools.silverfish import native_inventory_grant, native_loose_pickup, native_mushrooms, native_pickup_audio, native_world_loot, party, service
from tools.silverfish import native_resident_placed_pickup as pickup
from tools.silverfish import gameplay_snapshot, link, native_dead_drop, runtime
from tools.silverfish.authored_cash import SMALL_STACK
from tools.silverfish.local_bridge import LocalCommandDeferred, LocalCommandNotSubmitted, LocalCommandReplyUnavailable
from tools.silverfish.travel import CROSSROADS, OBSERVATORY


SESSION, EPOCH, SAVE, OPERATION, OTHER_OP, NEXT_EPOCH = (c * 32 for c in "123456")
OWNER = "00000000-0000-0000-0000-000000000001"
FRIEND = "00000000-0000-0000-0000-000000000002"
SOURCE = f"{OBSERVATORY}.Observitory_P:PersistentLevel.Bandage_BP_C_2"
OTHER = f"{OBSERVATORY}.Observitory_P:PersistentLevel.Bandage_BP_C_9"
STREAM_ACTOR = "/Game/Classes/Maps/CoopObservatoryCopy.Observitory_P:PersistentLevel.Bandage_BP_C_2"
STREAM_SOURCE = f"{OBSERVATORY}|{STREAM_ACTOR}"
CLASS = "/Game/Classes/Items/Bandage_BP.Bandage_BP_C"
CRITTER = f"critter:{OBSERVATORY}#41"
FROG = "/Game/Classes/Items/Item_LiveFrog.Item_LiveFrog_C"
SMUGGLER = "/Game/Classes/Maps/Maps_SafeZones/Shop_Smuggler_P"
HANDOFF_CLASS = "/Game/Classes/Items/Key_Items/Case_HandOff_01.Case_HandOff_01_C"
HANDOFF_SOURCE = f"{SMUGGLER}.Shop_Smuggler_P:PersistentLevel.Case_HandOff_01_C_1"
HANDOFF_STREAM = f"{SMUGGLER}|/WorkshopPack/Rooms/Upper-Lab-copy.Upper-Lab:PersistentLevel.Case_HandOff_01_C_1"
HANDOFF_QUEST = "Clct_HandOff_01"
HANDOFF_LEVEL = f"{SMUGGLER}.Shop_Smuggler_P:PersistentLevel"
HANDOFF_PAWN = f"Player_FP_C {HANDOFF_LEVEL}.Player_FP_C_0"
GUID, TEXT = "A" * 32, "(Ammo=7)"
DROP_POSE = {"position": [17391, -16852, 474], "rotation": [3, 91, -1], "scale": [1, 1, 1]}
ITEM = {"status": "claimed", "guid": GUID, "mode": 0, "text": TEXT}
HANDOFF = {"class_path": HANDOFF_CLASS, "quest": HANDOFF_QUEST, "transform": DROP_POSE}
CASH_SOURCE = f"{OBSERVATORY}.Observitory_P:PersistentLevel.{SMALL_STACK.class_name}_1"
STREAM_CASH_SOURCE = STREAM_SOURCE.rsplit(".", 1)[0] + f".{SMALL_STACK.class_name}_1"
CASH = {"status": "cash_credited", "mode": 2, "sequence": 20,
        "cash": {"amount": 42, "before": 10, "after": 52}}


def pawn(index):
    return f"Player_FP_C {OBSERVATORY}.Observitory_P:PersistentLevel.Player_FP_C_{index}"


class ProtocolTests(unittest.TestCase):
    def test_large_quest_census_round_trips_through_host_and_wire(self):
        loose = native_loose_pickup
        world = f"{SMUGGLER}.Shop_Smuggler_P"
        area = SMUGGLER
        records = [("schema", "1"), ("session", "host", "hosting", area, "1", "0"), (loose.QUEST_HEADER, "1")]
        sources = []
        for index in range(256):
            room = f"/CommunityMaps/Safehouse/Stockroom_{index // 8:02d}"
            source = f"{area}|{room}.Stockroom_{index // 8:02d}:PersistentLevel.Case_HandOff_01_C_{index}"
            sources.append(source)
            records.append((loose.QUEST_ROW, world, source, HANDOFF_QUEST, HANDOFF_CLASS,
                            str(index * 128), "15", "17", "0", "90", "0", "1", "1", "1"))
        status = runtime.Bridge(None, None)._parse_status(
            "".join("\t".join(record) + "\n" for record in records))
        status["save_scope"] = SAVE
        host = SimpleNamespace(last_game=status, control=SimpleNamespace(generation=SESSION), zone_epoch=EPOCH,
                               resident_native_host=True, stopping=False, transitioning=False,
                               native_checkpoint_unsafe=False, last_seen=time.monotonic(), party={
                                   loose.STATE: {sources[0]: {"mode": 2}},
                               })
        claims = pickup.HostClaims()
        frame = claims.quest_frame(host)
        self.assertIsNotNone(frame)
        self.assertEqual(list(frame["items"]), sources[1:])
        message = {"ok": True, "gameplay": {loose.QUEST_FRAME: frame}}
        payload = link._encode_response(message, snapshot=True)
        self.assertEqual(link._decode_response(payload)["result"], message)
        self.assertEqual(pickup.GuestView._authored_quest_items(
            frame, (SESSION, EPOCH, area, HANDOFF_PAWN)), frame["items"])
        # A header without sources is authoritative only for that visit.
        host.last_game[loose.QUEST_SOURCES] = {}
        self.assertEqual(claims.quest_frame(host)["items"], {})

    def test_dead_drop_uses_each_stock_occurrence_and_matching_class(self):
        for drop in native_dead_drop.BY_MAP.values():
            with self.subTest(quest=drop.quest):
                self.assertEqual(pickup.source_map(drop.occurrence, drop.class_path), drop.map)
                self.assertIsNone(pickup.source_map(drop.occurrence, CLASS))

    def test_mounted_quest_can_reuse_a_stock_dead_drop_bag_class(self):
        drop = native_dead_drop.CROSSROADS_DROP
        source = HANDOFF_STREAM.rsplit(".", 1)[0] + "." + drop.actor.split(" ", 1)[0] + "_7"
        target = pickup.target(EPOCH, source, drop.class_path)
        self.assertEqual(pickup.parse_target(target), (EPOCH, source, drop.class_path))
        request = ("1", pickup.ACTION, SAVE, SMUGGLER, OWNER, HANDOFF_PAWN, OPERATION, source, drop.class_path)
        header = f"{pickup.REPLY}\t1\t1\t{pickup.ACTION}\tclaimed\t-\n"
        body = f"item\t{GUID}\t2\t{TEXT}\nquest\t{HANDOFF_QUEST}\n"
        self.assertEqual(pickup.parse_reply(header + body, request),
                         {**ITEM, "mode": 2, "quest": HANDOFF_QUEST})
        stock_request = (*request[:3], drop.map, *request[4:7], drop.occurrence, drop.class_path)
        with self.assertRaises(pickup.PickupReplyError):
            pickup.parse_reply(header + body, stock_request)

    def test_critter_target_requires_the_exact_visit_map_and_stock_item_family(self):
        target = pickup.target(EPOCH, CRITTER, FROG)
        self.assertEqual(pickup.parse_target(target), (EPOCH, CRITTER, FROG))
        self.assertEqual(pickup.source_map(CRITTER, FROG), OBSERVATORY)
        for source, item in ((CRITTER, CLASS), (CRITTER.replace("#41", "#00041"), FROG),
                             (CRITTER.replace("#41", "#65536"), FROG), ("critter:Observatory#41", FROG)):
            with self.subTest(source=source, item=item), self.assertRaisesRegex(party.RuleError, "invalid_target"):
                pickup.target(EPOCH, source, item)

    def test_mushroom_publication_preserves_the_exact_patch_and_fruit_occurrence(self):
        for area, item in (
            (CROSSROADS, "/Game/Classes/Items/Item_BrownMushroom.Item_BrownMushroom_C"),
            ("/CommunityMaps/Forest-Edge", "/CommunityItems/Food/Item_SpottedCap.Item_SpottedCap_C"),
        ):
            with self.subTest(area=area):
                level = f"{area}.{area.rsplit('/', 1)[-1]}:PersistentLevel"
                patch = f"{level}.MushroomPatch_BP_C_4"
                actor = f"{level}.{item.split('.')[1]}_5"
                fields = ("native-mushroom", area, patch, GUID, actor, item,
                          "-1", "0", "0", "0", "0", "0", "0", "1", "1", "1")
                row = native_mushrooms.parse(fields, "hosting", area)
                frame = {"map": area, "epoch": EPOCH, "items": {row["id"]: row}}
                legacy, = native_world_loot._mushroom_items(frame, area, EPOCH, False)
                resident, = native_world_loot._mushroom_items(frame, area, EPOCH, True)
                self.assertEqual((resident.identity, legacy.claim_target), (row["id"], row["id"]))
                source = native_mushrooms.placed_source(patch, GUID)
                self.assertEqual(pickup.parse_target(resident.claim_target), (EPOCH, source, item))
                self.assertEqual(pickup.source_map(source, item), area)
                self.assertIsNone(pickup.source_map(source.replace(GUID, "0" * 32), item))
                self.assertIsNone(pickup.source_map(source.replace("MushroomPatch_BP_C", "OtherActor_C"), item))
                self.assertEqual(list(native_world_loot._mushroom_items(frame, area, NEXT_EPOCH, True)), [])
                with self.assertRaisesRegex(ValueError, "Invalid stock mushroom source"):
                    other = actor.replace(area, "/OtherMaps/Shelter", 1)
                    native_mushrooms.parse((*fields[:4], other, *fields[5:]), "hosting", area)

    def test_streamed_mushroom_targets_keep_the_parent_and_allow_the_stock_spawn_level(self):
        area = "/CommunityMaps/Forest-Edge"
        room = "/OtherMount/Cell-2.CellTemplate:PersistentLevel"
        patch = f"{area}|{room}.MushroomPatch_BP_C_4"
        item = "/CommunityItems/Food/Item_SpottedCap.Item_SpottedCap_C"
        persistent = f"{area}.Forest-Edge:PersistentLevel"
        for level in (room, persistent):
            with self.subTest(level=level):
                actor = f"{level}.Item_SpottedCap_C_5"
                fields = ("native-mushroom", area, patch, GUID, actor, item,
                          "-1", "0", "0", "0", "0", "0", "0", "1", "1", "1")
                row = native_mushrooms.parse(fields, "hosting", area)
                frame = {"map": area, "epoch": EPOCH, "items": {row["id"]: row}}
                resident, = native_world_loot._mushroom_items(frame, area, EPOCH, True)
                self.assertEqual(pickup.parse_target(resident.claim_target),
                                 (EPOCH, native_mushrooms.placed_source(patch, GUID), item))
                unrelated = "/OtherMount/Cell-3.CellTemplate:PersistentLevel.Item_SpottedCap_C_5"
                for wrong_patch, wrong_fruit in ((patch, unrelated), (patch.split("|")[1], actor),
                                                (patch.replace(area, "/CommunityMaps/Other"), actor)):
                    with self.assertRaisesRegex(ValueError, "Invalid stock mushroom source"):
                        native_mushrooms.parse((*fields[:2], wrong_patch, GUID, wrong_fruit, *fields[5:]),
                                               "hosting", area)
        self.assertNotEqual(native_mushrooms.identity(patch, GUID),
                            native_mushrooms.identity(f"{persistent}.MushroomPatch_BP_C_4", GUID))

    def test_streamed_target_qualifies_the_parent_package_and_distinguishes_the_persistent_twin(self):
        target = pickup.target(EPOCH, STREAM_SOURCE, CLASS)
        self.assertEqual(pickup.parse_target(target), (EPOCH, STREAM_SOURCE, CLASS))
        self.assertEqual(pickup.source_map(STREAM_SOURCE, CLASS), OBSERVATORY)
        self.assertNotEqual(target, pickup.target(EPOCH, SOURCE, CLASS))
        cash_target = pickup.target(EPOCH, STREAM_CASH_SOURCE, SMALL_STACK.class_path)
        self.assertEqual(pickup.parse_target(cash_target), (EPOCH, STREAM_CASH_SOURCE, SMALL_STACK.class_path))
        self.assertEqual(pickup.source_map(STREAM_CASH_SOURCE, SMALL_STACK.class_path), OBSERVATORY)
        self.assertNotEqual(cash_target, pickup.target(EPOCH, CASH_SOURCE, SMALL_STACK.class_path))
        for source, item in ((f"{OBSERVATORY}|{SOURCE}", CLASS), (STREAM_ACTOR, CLASS),
                             (STREAM_SOURCE + "|alias", CLASS), (STREAM_CASH_SOURCE + "|alias", SMALL_STACK.class_path)):
            with self.subTest(source=source, item=item), self.assertRaisesRegex(party.RuleError, "invalid_target"):
                pickup.target(EPOCH, source, item)

    def test_compact_host_and_guest_receipts_require_ticket_verb_and_exact_merge_math(self):
        request = ("1", pickup.ACTION, SAVE, OBSERVATORY, OWNER, pawn(1), OPERATION, SOURCE, CLASS)
        header = f"{pickup.REPLY}\t1\t1\t{pickup.ACTION}\t"
        row = f"item\t{GUID}\t0\t{TEXT}\n"
        self.assertEqual(pickup.parse_reply(header + "claimed\t-\n" + row, request), ITEM)
        self.assertEqual(pickup.parse_reply(header + "claimed\t-\n" + row.replace("\t0\t", "\t1\t"), request),
                         {**ITEM, "mode": 1})
        merge = ("merged\t-\n" + row + "merge\t4\t3\t7\n")
        self.assertEqual(pickup.parse_reply(header + merge, request)["merge"], {"amount": 4, "before": 3, "after": 7})
        for invalid in (header + merge[:-2] + "8\n", header.replace("\t1\t1\t", "\t1\t2\t") + merge,
                        header + "claimed\t-\n" + row + row, header + "merged\t-\n" + row,
                        header + "claimed\t-\n" + row.replace("\t0\t", "\t3\t")):
            with self.subTest(invalid=invalid), self.assertRaises(pickup.PickupReplyError):
                pickup.parse_reply(invalid, request)
        with self.assertRaisesRegex(pickup.PickupRefused, "source_unavailable"):
            pickup.parse_reply(header + "error\tnative_placed_pickup_source_unavailable\n", request)
        view = ("1", pickup.VIEW, SESSION, EPOCH, SAVE, OBSERVATORY, pawn(1), SOURCE, CLASS, "retire")
        acknowledgment = f"{pickup.REPLY}\t1\t1\t{pickup.VIEW}\tretired\t-\n"
        self.assertEqual(pickup.parse_reply(acknowledgment, view), {"status": "retired"})
        with self.assertRaises(pickup.PickupReplyError):
            pickup.parse_reply(acknowledgment, (*view[:-1], "restore"))

    def test_authored_quest_metadata_requires_a_sealed_persistent_claim(self):
        request = ("1", pickup.ACTION, SAVE, SMUGGLER, OWNER, HANDOFF_PAWN, OPERATION, HANDOFF_SOURCE, HANDOFF_CLASS)
        header = f"{pickup.REPLY}\t1\t1\t{pickup.ACTION}\tclaimed\t-\n"
        item = f"item\t{GUID}\t2\t{TEXT}\n"
        quest = f"quest\t{HANDOFF_QUEST}\n"
        self.assertEqual(pickup.parse_reply(header + item + quest, request),
                         {**ITEM, "mode": 2, "quest": HANDOFF_QUEST})
        merged = header.replace("\tclaimed\t", "\tmerged\t")
        merge = "merge\t4\t3\t7\n"
        self.assertEqual(pickup.parse_reply(merged + item + merge + quest, request),
                         {**ITEM, "status": "merged", "mode": 2, "quest": HANDOFF_QUEST,
                          "merge": {"amount": 4, "before": 3, "after": 7}})
        for body in (item + quest + merge, item + merge + quest + quest,
                     item.replace("\t2\t", "\t1\t") + merge + quest):
            with self.subTest(body=body), self.assertRaises(pickup.PickupReplyError):
                pickup.parse_reply(merged + body, request)
        for body in (item.replace("\t2\t", "\t0\t") + quest, item + "quest\tUnexpected Id\n", item + quest + quest):
            with self.subTest(body=body), self.assertRaises(pickup.PickupReplyError):
                pickup.parse_reply(header + body, request)
        with self.assertRaises(pickup.PickupReplyError):
            pickup.parse_reply(header + item + quest, (*request[:3], OBSERVATORY, *request[4:]))

    def test_stock_respawn_census_checks_exact_occurrences_scope_and_revision(self):
        request = ("1", pickup.RESPAWNS, SAVE, OBSERVATORY, pawn(0), "0")
        header = "\t".join((pickup.RESPAWN_REPLY, "1", *request[:5], "accepted", "2")) + "\n"
        row = f"stock\t{SOURCE}\t{CLASS}\thidden\n"
        self.assertEqual(pickup.parse_respawns(header + row, request),
                         {"revision": 2, "rows": {SOURCE: (CLASS, False)}})
        self.assertEqual(pickup.parse_respawns(header, (*request[:-1], "2")), {"revision": 2, "rows": None})
        for bad in (header + row + row, header + row.replace(OBSERVATORY, CROSSROADS),
                    header.replace(SAVE, SESSION) + row):
            with self.assertRaises(pickup.PickupReplyError):
                pickup.parse_respawns(bad, request)

    def test_placed_cash_receipt_preserves_the_exact_stock_value_and_wallet_change(self):
        request = ("1", pickup.ACTION, SAVE, OBSERVATORY, OWNER, pawn(1), OPERATION, CASH_SOURCE, SMALL_STACK.class_path)
        self.assertEqual(pickup.parse_target(pickup.target(EPOCH, CASH_SOURCE, SMALL_STACK.class_path)),
                         (EPOCH, CASH_SOURCE, SMALL_STACK.class_path))
        header = f"{pickup.REPLY}\t1\t1\t{pickup.ACTION}\tcash_credited\t-\n"
        self.assertEqual(pickup.parse_reply(header + "cash\t2\t42\t10\t52\t20\n", request), CASH)
        for body in ("cash\t2\t42\t10\t51\t20\n", "cash\t2\t80\t10\t90\t20\n",
                     "cash\t1\t42\t10\t52\t20\n", "cash\t2\t42\t10\t52\t0\n"):
            with self.subTest(body=body), self.assertRaises(pickup.PickupReplyError):
                pickup.parse_reply(header + body, request)
        with self.assertRaises(pickup.PickupReplyError):
            pickup.parse_reply(header + "cash\t2\t42\t10\t52\t20\n", (*request[:-1], CLASS))


class HostClaimsTests(unittest.IsolatedAsyncioTestCase):
    def setUp(self):
        campaign = party.new_party()
        for player in ("host", OWNER, FRIEND):
            party.add_player(campaign, player)
        self.host = SimpleNamespace(
            resident_native_host=True, stopping=False, transitioning=False, native_checkpoint_unsafe=False,
            zone_epoch=EPOCH, control=SimpleNamespace(generation=SESSION, event=Mock()), party=campaign,
            last_game={"state": "hosting", "map": OBSERVATORY, "save_scope": SAVE,
                       "pawns": {"local": {"name": pawn(0)}, "guest": {"name": pawn(1)}, "guest2": {"name": pawn(2)}}},
            native_recipients=lambda: {OWNER: {"pawn": pawn(1), "connected": True},
                                       FRIEND: {"pawn": pawn(2), "connected": True}},
            pending_host_save=False, queue_guest_save=Mock(), checkpoint_native=AsyncMock(),
        )
        self.bridge = SimpleNamespace(local_bridge=object(), command=AsyncMock(return_value=ITEM))
        self.worker = pickup.HostClaims()
        self.request = pickup.target(EPOCH, SOURCE, CLASS)

    async def test_dead_drop_winner_is_typed_and_terminal_across_visits_for_either_seat(self):
        for drop, owner in ((native_dead_drop.CROSSROADS_DROP, OWNER), (native_dead_drop.METRO_DROP, "host")):
            with self.subTest(quest=drop.quest, owner=owner):
                self.setUp()
                local, guest = (f"Player_FP_C {drop.world}:PersistentLevel.Player_FP_C_{idx}" for idx in (0, 1))
                report = native_dead_drop.parse(
                    [native_dead_drop.TAG, "stock-active", drop.map, drop.actor, local, "-",
                     *(str(axis) for axes in DROP_POSE.values() for axis in axes)],
                    "hosting", drop.map)
                self.host.native_recipients = lambda: {OWNER: {"pawn": guest, "connected": True}}
                self.host.last_game.update(map=drop.map, pawns={"local": {"name": local}, "guest": {"name": guest}},
                                           native_dead_drop=report)
                self.host.last_seen = time.monotonic()
                self.assertEqual(native_dead_drop.frame(self.host), drop.frame(EPOCH, DROP_POSE))
                self.bridge.command.return_value = {**ITEM, "mode": 2}
                claim = pickup.target(EPOCH, drop.occurrence, drop.class_path)
                first = await self.worker.claim(self.host, self.bridge, owner, claim, OPERATION)
                self.assertEqual(await self.worker.claim(self.host, self.bridge, owner, claim, OPERATION), first)
                self.assertEqual(first[native_loose_pickup.PROOF]["mode"], 2)
                self.assertEqual(native_inventory_grant.PICKUP in first, owner != "host")
                self.assertEqual(native_dead_drop.frame(self.host), {})
                self.assertTrue(self.host.pending_host_save)
                self.host.zone_epoch = NEXT_EPOCH
                self.assertEqual(self.worker.frame(self.host)["items"], {drop.occurrence: drop.class_path})
                with self.assertRaisesRegex(party.RuleError, "already_claimed"):
                    await self.worker.claim(self.host, self.bridge, owner,
                                            pickup.target(NEXT_EPOCH, drop.occurrence, drop.class_path), OTHER_OP)
                self.bridge.command.assert_awaited_once()
                self.host.checkpoint_native.assert_not_awaited()

    async def test_simultaneous_streamed_cash_pickups_credit_one_shared_wallet_and_replay_one_notice(self):
        entered, complete = asyncio.Event(), asyncio.Event()
        self.host.pickup_audio = native_pickup_audio.PickupAudio()
        self.host.last_game.update(sequence=17, native_wallet=10)
        self.bridge.remember_local_wallet = Mock(side_effect=lambda game, receipt: {
            **game, "native_wallet": receipt["native_wallet"],
        })

        async def cash_command(*_args, **_kwargs):
            entered.set()
            await complete.wait()
            return CASH

        self.bridge.command.side_effect = cash_command
        request = pickup.target(EPOCH, STREAM_CASH_SOURCE, SMALL_STACK.class_path)
        winner = asyncio.create_task(self.worker.claim(self.host, self.bridge, OWNER, request, OPERATION))
        await entered.wait()
        competing = asyncio.create_task(self.worker.claim(self.host, self.bridge, "host", request, OTHER_OP))
        complete.set()
        outcome = await winner
        with self.assertRaisesRegex(party.RuleError, "already_claimed"):
            await competing
        self.assertEqual(await self.worker.claim(self.host, self.bridge, OWNER, request, OPERATION), outcome)
        self.assertNotIn(native_inventory_grant.PICKUP, outcome)
        self.assertEqual(outcome[native_loose_pickup.PROOF]["wallet_credit"], CASH["cash"])
        self.assertEqual(self.host.party["economy"]["wallet"], 52)
        self.assertEqual(self.host.pickup_audio.frame(self.host.last_game, EPOCH)["cash"], {OPERATION: 42})
        self.assertEqual(self.worker.frame(self.host)["items"], {STREAM_CASH_SOURCE: SMALL_STACK.class_path})
        self.assertTrue(self.host.pending_host_save)
        self.bridge.command.assert_awaited_once()
        self.bridge.remember_local_wallet.assert_called_once()
        self.host.queue_guest_save.assert_not_called()
        self.host.checkpoint_native.assert_not_awaited()
        native_loose_pickup.validate_records(self.host.party, (OWNER, FRIEND))

    async def test_critter_pickup_replays_only_the_native_winner_without_world_save_entry(self):
        request = pickup.target(EPOCH, CRITTER, FROG)
        self.bridge.command.side_effect = [ITEM, pickup.PickupRefused("native_placed_pickup_already_claimed")]
        result = await self.worker.claim(self.host, self.bridge, OWNER, request, OPERATION)
        self.assertEqual(result[native_loose_pickup.PROOF]["actor"], CRITTER)
        self.assertEqual(result[native_inventory_grant.PICKUP]["guid"], GUID)
        with self.assertRaisesRegex(party.RuleError, "already_claimed"):
            await self.worker.claim(self.host, self.bridge, FRIEND, request, OTHER_OP)
        self.assertEqual(await self.worker.claim(self.host, self.bridge, OWNER, request, OPERATION), result)
        self.assertNotIn(native_loose_pickup.STATE, self.host.party)
        self.assertFalse(self.host.party["receipts"].get(OWNER))
        self.assertEqual(self.worker.frame(self.host)["items"], {})
        self.host.queue_guest_save.assert_called_once_with(OWNER, pawn(1))
        self.host.checkpoint_native.assert_not_awaited()

    async def test_mushroom_yields_a_typed_merge_and_keeps_stock_regrowth_at_normal_save_boundaries(self):
        patch = f"{OBSERVATORY}|/OtherMount/Cell-2.CellTemplate:PersistentLevel.MushroomPatch_BP_C_4"
        source = native_mushrooms.placed_source(patch, "B" * 32)
        item = "/Game/Classes/Items/Item_BrownMushroom.Item_BrownMushroom_C"
        request = pickup.target(EPOCH, source, item)
        merge = {"amount": 1, "before": 6, "after": 7}
        self.bridge.command.side_effect = [
            {**ITEM, "status": "merged", "merge": merge},
            pickup.PickupRefused("native_mushroom_source_unavailable"),
        ]
        result = await self.worker.claim(self.host, self.bridge, OWNER, request, OPERATION)
        self.assertEqual(result[native_loose_pickup.PROOF]["stack_merge"], merge)
        self.assertEqual(result[native_inventory_grant.PICKUP]["guid"], GUID)
        with self.assertRaisesRegex(party.RuleError, "source_unavailable"):
            await self.worker.claim(self.host, self.bridge, FRIEND, request, OTHER_OP)
        self.assertEqual(await self.worker.claim(self.host, self.bridge, OWNER, request, OPERATION), result)
        self.assertEqual(self.bridge.command.await_args_list[0].args[-2:], (source, item))
        self.assertTrue(self.host.pending_host_save)
        self.assertNotIn(native_loose_pickup.STATE, self.host.party)
        self.host.queue_guest_save.assert_called_once_with(OWNER, pawn(1))
        self.host.checkpoint_native.assert_not_awaited()

    async def test_competing_host_and_guest_claim_only_publish_winner_and_replay_same_revision(self):
        entered = asyncio.Event()
        complete = asyncio.Event()

        async def dispatch(*_args, **_kwargs):
            entered.set()
            await complete.wait()
            return {**ITEM, "status": "merged", "merge": {"amount": 4, "before": 3, "after": 7}}

        self.bridge.command.side_effect = dispatch
        first = asyncio.create_task(self.worker.claim(self.host, self.bridge, OWNER, self.request, OPERATION))
        await entered.wait()
        second = asyncio.create_task(self.worker.claim(self.host, self.bridge, "host", self.request, OTHER_OP))
        complete.set()
        outcome = await first
        with self.assertRaisesRegex(party.RuleError, "already_claimed"):
            await second
        self.host.party["players"][OWNER]["downed"] = True
        self.host.party["players"][OWNER]["health"] = 0
        self.assertEqual(await self.worker.claim(self.host, self.bridge, OWNER, self.request, OPERATION), outcome)
        typed = outcome[native_inventory_grant.PICKUP]
        self.assertEqual((typed["owner"], typed["guid"], typed["revision"], typed["previous_pickup"]), (OWNER, GUID, 1, 0))
        receipt = self.host.party["receipts"][OWNER][0]["result"]
        self.assertNotIn(native_inventory_grant.PICKUP, receipt)
        self.assertEqual(receipt[native_loose_pickup.PROOF]["stack_merge"], {"amount": 4, "before": 3, "after": 7})
        native_loose_pickup.validate_records(self.host.party, (OWNER, FRIEND))
        self.assertEqual(self.worker.frame(self.host)["items"], {SOURCE: CLASS})
        self.host.zone_epoch = NEXT_EPOCH
        self.assertEqual(self.worker.frame(self.host)["items"], {})
        with self.assertRaisesRegex(party.RuleError, "visit_unavailable"):
            await self.worker.claim(self.host, self.bridge, OWNER, self.request, OPERATION)
        self.bridge.command.assert_awaited_once()
        self.host.queue_guest_save.assert_called_once_with(OWNER, pawn(1))
        self.host.checkpoint_native.assert_not_awaited()

    async def test_auto_equip_request_is_replayed_only_with_the_original_route(self):
        request = pickup.target(EPOCH, SOURCE, CLASS, auto_equip=True)
        self.assertEqual(pickup.parse_target(request), (EPOCH, SOURCE, CLASS))
        first = await self.worker.claim(self.host, self.bridge, OWNER, request, OPERATION)
        self.assertEqual(await self.worker.claim(self.host, self.bridge, OWNER, request, OPERATION), first)
        with self.assertRaisesRegex(party.RuleError, "operation_id_conflict"):
            await self.worker.claim(self.host, self.bridge, OWNER, self.request, OPERATION)
        self.bridge.command.assert_awaited_once_with(
            pickup.ACTION, SAVE, OBSERVATORY, OWNER, pawn(1), OPERATION, SOURCE, CLASS, "auto",
            timeout=2, update_status=False)
        self.host.checkpoint_native.assert_not_awaited()

    async def test_persistent_pickup_marks_host_dirty_and_retires_source_on_revisit(self):
        self.bridge.command.return_value = {**ITEM, "mode": 2}
        outcome = await self.worker.claim(self.host, self.bridge, OWNER, self.request, OPERATION)
        self.assertEqual(outcome[native_loose_pickup.PROOF]["mode"], 2)
        self.assertTrue(self.host.pending_host_save)
        self.host.queue_guest_save.assert_called_once_with(OWNER, pawn(1))
        self.host.checkpoint_native.assert_not_awaited()

        self.host.zone_epoch = NEXT_EPOCH
        self.assertEqual(self.worker.frame(self.host)["items"], {SOURCE: CLASS})
        with self.assertRaisesRegex(party.RuleError, "already_claimed"):
            await self.worker.claim(self.host, self.bridge, FRIEND, pickup.target(NEXT_EPOCH, SOURCE, CLASS), OTHER_OP)
        self.bridge.command.assert_awaited_once()

    async def test_confirmed_streamed_claim_hydrates_only_the_current_host_visit_and_preserves_twins(self):
        self.bridge.remember_local_wallet = Mock(side_effect=lambda game, receipt: {
            **game, "native_wallet": receipt["native_wallet"],
        })
        self.bridge.command.side_effect = [{**ITEM, "mode": 2}, CASH]
        for source, operation, class_path in (
                (STREAM_SOURCE, OPERATION, CLASS), (STREAM_CASH_SOURCE, OTHER_OP, SMALL_STACK.class_path)):
            result = await self.worker.claim(self.host, self.bridge, OWNER,
                                             pickup.target(EPOCH, source, class_path), operation)
            self.assertEqual(result[native_loose_pickup.PROOF]["mode"], 2)
        self.assertEqual(self.worker.frame(self.host)["items"],
                         {STREAM_SOURCE: CLASS, STREAM_CASH_SOURCE: SMALL_STACK.class_path})
        self.host.zone_epoch = NEXT_EPOCH
        self.bridge.command.reset_mock()
        self.bridge.command.side_effect = [
            LocalCommandNotSubmitted(), {"revision": 0, "rows": None},
            {"status": "retired"}, {"revision": 0, "rows": None},
            {"status": "retired"}, {"revision": 0, "rows": None},
        ]
        for expected, class_path in (
                (STREAM_SOURCE, CLASS), (STREAM_CASH_SOURCE, SMALL_STACK.class_path), (STREAM_SOURCE, CLASS)):
            self.worker._next_stock_probe = 0
            await self.worker.refresh_respawns(self.host, self.bridge)
            visit_args = (pickup.VIEW, SESSION, NEXT_EPOCH, SAVE, OBSERVATORY, pawn(0),
                          expected, class_path, "retire-streamed-host")
            self.bridge.command.assert_any_await(*visit_args, timeout=.25, update_status=False, skip_if_busy=True)
            self.assertEqual(self.bridge.command.await_args_list[-2].args, visit_args)
            self.assertEqual(self.bridge.command.await_args_list[-1].args[0], pickup.RESPAWNS)
        self.assertFalse(self.worker._retirements)

        self.host.last_game["pawns"]["local"]["name"] = pawn(3)
        self.bridge.command.reset_mock()
        self.bridge.command.side_effect = [{"status": "retired"}, {"revision": 0, "rows": None}]
        self.worker._next_stock_probe = 0
        await self.worker.refresh_respawns(self.host, self.bridge)
        self.assertEqual(self.bridge.command.await_args_list[0].args,
                         (pickup.VIEW, SESSION, NEXT_EPOCH, SAVE, OBSERVATORY, pawn(3),
                          STREAM_SOURCE, CLASS, "retire-streamed-host"))
        self.host.checkpoint_native.assert_not_awaited()

    async def test_timed_pickup_reappears_on_stock_revisit_without_eager_save_or_stale_hide(self):
        self.bridge.command.return_value = {**ITEM, "mode": 1}
        outcome = await self.worker.claim(self.host, self.bridge, OWNER, self.request, OPERATION)
        self.assertEqual(outcome[native_loose_pickup.PROOF]["mode"], 1)
        self.assertTrue(self.host.pending_host_save)
        self.assertEqual(self.worker.frame(self.host)["items"], {SOURCE: CLASS})
        self.host.checkpoint_native.assert_not_awaited()

        self.host.zone_epoch = NEXT_EPOCH
        new_target = pickup.target(NEXT_EPOCH, SOURCE, CLASS)
        self.assertEqual(self.worker.frame(self.host)["items"], {})
        with self.assertRaisesRegex(party.RuleError, "already_claimed"):
            await self.worker.claim(self.host, self.bridge, FRIEND, new_target, OTHER_OP)
        self.bridge.command.return_value = {"revision": 2, "rows": {SOURCE: (CLASS, False), OTHER: (CLASS, False)}}
        await self.worker.refresh_respawns(self.host, self.bridge)
        self.assertEqual(self.worker.frame(self.host)["items"], {SOURCE: CLASS, OTHER: CLASS})
        with self.assertRaisesRegex(party.RuleError, "already_claimed"):
            await self.worker.claim(self.host, self.bridge, FRIEND, new_target, OTHER_OP)

        # The stock rest/clock expires the activation. A new visit sees the newly loaded source.
        final_epoch = "7" * 32
        self.host.zone_epoch = final_epoch
        self.bridge.command.return_value = {"revision": 2, "rows": {SOURCE: (CLASS, True), OTHER: (CLASS, False)}}
        await self.worker.refresh_respawns(self.host, self.bridge)
        self.assertEqual(self.worker.frame(self.host)["items"], {OTHER: CLASS})
        self.bridge.command.return_value = {**ITEM, "mode": 1}
        await self.worker.claim(self.host, self.bridge, FRIEND, pickup.target(final_epoch, SOURCE, CLASS), OTHER_OP)
        self.assertEqual(self.worker.frame(self.host)["items"], {SOURCE: CLASS, OTHER: CLASS})
        self.host.checkpoint_native.assert_not_awaited()

    async def test_streamed_timed_pickup_can_be_reclaimed_after_stock_replenishes_in_same_visit(self):
        request = pickup.target(EPOCH, STREAM_SOURCE, CLASS)
        self.bridge.command.return_value = {**ITEM, "mode": 1}
        first = await self.worker.claim(self.host, self.bridge, OWNER, request, OPERATION)
        self.assertEqual(self.worker.frame(self.host)["items"], {STREAM_SOURCE: CLASS})
        with self.assertRaisesRegex(party.RuleError, "already_claimed"):
            await self.worker.claim(self.host, self.bridge, FRIEND, request, OTHER_OP)

        self.bridge.command.return_value = {"revision": 2, "rows": {STREAM_SOURCE: (CLASS, True), SOURCE: (CLASS, False)}}
        await self.worker.refresh_respawns(self.host, self.bridge)
        frame = self.worker.frame(self.host)
        self.assertEqual(frame["items"], {SOURCE: CLASS})
        self.assertEqual(frame["replenished"], {STREAM_SOURCE: CLASS})
        self.assertEqual(await self.worker.claim(self.host, self.bridge, OWNER, request, OPERATION), first)

        self.bridge.command.return_value = {**ITEM, "mode": 1, "guid": "B" * 32}
        second = await self.worker.claim(self.host, self.bridge, FRIEND, request, OTHER_OP)
        self.assertEqual(second[native_loose_pickup.PROOF]["guid"], "B" * 32)
        frame = self.worker.frame(self.host)
        self.assertEqual(frame["items"], {SOURCE: CLASS, STREAM_SOURCE: CLASS})
        self.assertNotIn("replenished", frame)
        self.host.checkpoint_native.assert_not_awaited()

    async def test_streamed_timed_pickup_ignores_availability_sample_racing_the_claim(self):
        reading, finish = asyncio.Event(), asyncio.Event()

        async def reply(action, *_fields, **_options):
            if action == pickup.RESPAWNS:
                reading.set()
                await finish.wait()
                return {"revision": 2, "rows": {STREAM_SOURCE: (CLASS, True)}}
            return {**ITEM, "mode": 1}

        self.bridge.command.side_effect = reply
        probe = asyncio.create_task(self.worker.refresh_respawns(self.host, self.bridge))
        await reading.wait()
        request = pickup.target(EPOCH, STREAM_SOURCE, CLASS)
        await self.worker.claim(self.host, self.bridge, OWNER, request, OPERATION)
        finish.set()
        await probe
        frame = self.worker.frame(self.host)
        self.assertEqual(frame["items"], {STREAM_SOURCE: CLASS})
        self.assertNotIn("replenished", frame)
        with self.assertRaisesRegex(party.RuleError, "already_claimed"):
            await self.worker.claim(self.host, self.bridge, FRIEND, request, OTHER_OP)

    async def test_late_join_sees_stock_hidden_source_without_a_coop_claim(self):
        self.bridge.command.return_value = {"revision": 2, "rows": {SOURCE: (CLASS, False)}}
        await self.worker.refresh_respawns(self.host, self.bridge)
        self.assertNotIn(native_loose_pickup.STATE, self.host.party)
        frame = self.worker.frame(self.host)
        self.assertEqual(frame["items"], {SOURCE: CLASS})
        view = pickup.GuestView()
        scope = SESSION, EPOCH, OBSERVATORY, pawn(1)
        self.bridge.command.return_value = {"status": "retired"}
        client = SimpleNamespace(bridge=self.bridge, stock_interaction_scope=lambda: scope, last_game={"save_scope": SAVE})
        await view.project(client, frame)
        self.assertEqual(view.hidden, {SOURCE: CLASS})

    async def test_stock_respawn_revision_debounces_unchanged_observations_and_rechecks_new_visits(self):
        now = 0
        self.host.last_game[pickup.RESPAWN_REVISION] = 2
        self.bridge.command.side_effect = [
            {"revision": 2, "rows": {STREAM_SOURCE: (CLASS, False)}},
            LocalCommandNotSubmitted(),
            {"revision": 3, "rows": {STREAM_SOURCE: (CLASS, True)}},
            {"revision": 3, "rows": {STREAM_SOURCE: (CLASS, False)}},
        ]
        with patch.object(pickup, "time", SimpleNamespace(monotonic=lambda: now)):
            for now in range(12):
                await self.worker.refresh_respawns(self.host, self.bridge)
            self.assertEqual(self.bridge.command.await_count, 1)
            self.assertEqual(self.worker.frame(self.host)["items"], {STREAM_SOURCE: CLASS})

            self.host.last_game[pickup.RESPAWN_REVISION] = 3
            for now in (12, 13, 14):
                await self.worker.refresh_respawns(self.host, self.bridge)
            self.assertEqual(self.bridge.command.await_count, 3)
            self.assertEqual(self.worker.frame(self.host)["items"], {})
            self.assertEqual(self.worker.frame(self.host)["replenished"], {STREAM_SOURCE: CLASS})

            self.host.zone_epoch = NEXT_EPOCH
            now = 15
            await self.worker.refresh_respawns(self.host, self.bridge)
            self.assertEqual(self.bridge.command.await_count, 4)
            self.assertEqual(self.bridge.command.await_args.args[-1], "0")
            self.assertEqual(self.worker.frame(self.host)["items"], {STREAM_SOURCE: CLASS})
            self.assertNotIn("replenished", self.worker.frame(self.host))

    async def test_stock_timer_replenishes_streamed_pickup_without_a_coop_claim_after_rebind(self):
        def sample(revision, available):
            self.host.last_game[pickup.RESPAWN_REVISION] = revision
            self.bridge.command.return_value = {"revision": revision, "rows": {
                STREAM_SOURCE: (CLASS, available), SOURCE: (CLASS, False),
                STREAM_SOURCE.rsplit("_", 1)[0] + "_9": (CLASS, True),
            }}

        now = 1
        scope = SESSION, EPOCH, OBSERVATORY, pawn(1)
        bridge = SimpleNamespace(command=AsyncMock(side_effect=[{"status": "retired"}, {"status": "retired"},
                                                                {"status": "replenished"}, {"status": "retired"}]))
        client = SimpleNamespace(bridge=bridge, stock_interaction_scope=lambda: scope, last_game={"save_scope": SAVE})
        view = pickup.GuestView()
        with patch.object(pickup, "time", SimpleNamespace(monotonic=lambda: now)):
            sample(2, False)
            await self.worker.refresh_respawns(self.host, self.bridge)
            first = self.worker.frame(self.host)
            await view.project(client, first)
            self.assertEqual(view.hidden, {STREAM_SOURCE: CLASS, SOURCE: CLASS})
            self.assertNotIn("replenished", first)

            now += 2
            sample(3, True)
            await self.worker.refresh_respawns(self.host, self.bridge)
            frame = self.worker.frame(self.host)
            self.assertEqual(frame["items"], {SOURCE: CLASS})
            self.assertEqual(frame["replenished"], {STREAM_SOURCE: CLASS})
            self.assertNotIn(native_loose_pickup.STATE, self.host.party)

            scope = (*scope[:3], pawn(3))
            await view.project(client, frame)
            await view.project(client, dict(frame))
        self.assertEqual(view.hidden, {SOURCE: CLASS})
        self.assertEqual([(call.args[5], call.args[6], call.args[8]) for call in bridge.command.await_args_list],
                         [(pawn(1), STREAM_SOURCE, "retire"), (pawn(1), SOURCE, "retire"),
                          (pawn(3), STREAM_SOURCE, "replenish"), (pawn(3), SOURCE, "retire")])
        self.host.checkpoint_native.assert_not_awaited()

    async def test_unchanged_respawn_revision_does_not_delay_permanent_retirement(self):
        self.host.last_game[pickup.RESPAWN_REVISION] = 2
        self.bridge.command.side_effect = [
            {"revision": 2, "rows": {}}, {**ITEM, "mode": 2}, {"status": "retired"},
        ]
        await self.worker.refresh_respawns(self.host, self.bridge)
        await self.worker.claim(self.host, self.bridge, OWNER, pickup.target(EPOCH, STREAM_SOURCE, CLASS), OPERATION)
        self.host.last_game["pawns"]["local"]["name"] = pawn(3)
        self.worker._next_stock_probe = 0
        await self.worker.refresh_respawns(self.host, self.bridge)
        self.assertEqual([attempt.args[0] for attempt in self.bridge.command.await_args_list],
                         [pickup.RESPAWNS, pickup.ACTION, pickup.VIEW])
        self.assertEqual(self.bridge.command.await_args.args[8], "retire-streamed-host")
        self.assertEqual(self.worker.frame(self.host)["items"], {STREAM_SOURCE: CLASS})

    async def test_authored_quest_claim_survives_a_revisit_and_suppresses_stale_placement_rows(self):
        await self._assert_quest_claim_survives_revisit(HANDOFF_SOURCE, HANDOFF_STREAM)

    async def test_streamed_quest_claim_leaves_the_persistent_item_with_the_same_leaf_available(self):
        await self._assert_quest_claim_survives_revisit(HANDOFF_STREAM, HANDOFF_SOURCE)

    async def test_streamed_quest_stack_merge_survives_replay_and_revisit(self):
        await self._assert_quest_claim_survives_revisit(
            HANDOFF_STREAM, HANDOFF_SOURCE, merge={"amount": 4, "before": 3, "after": 7})

    async def test_mounted_quest_claim_retires_only_its_reused_dead_drop_bag(self):
        drop = native_dead_drop.CROSSROADS_DROP
        leaf = drop.actor.split(" ", 1)[0] + "_7"
        source = HANDOFF_STREAM.rsplit(".", 1)[0] + "." + leaf
        alternate = HANDOFF_SOURCE.rsplit(".", 1)[0] + "." + leaf
        scope = SESSION, EPOCH, SMUGGLER, HANDOFF_PAWN
        row = {**HANDOFF, "class_path": drop.class_path}
        frame = {"map": SMUGGLER, "epoch": EPOCH, "items": {source: row}}
        bridge = SimpleNamespace(command=AsyncMock(return_value={"status": "placed"}))
        client = SimpleNamespace(bridge=bridge, stock_interaction_scope=lambda: scope,
                                 last_game={"save_scope": SAVE}, gameplay_seen=time.monotonic(),
                                 gameplay={native_loose_pickup.QUEST_FRAME: frame})
        await pickup.GuestView().project_authored_quests(client, frame, scope)
        bridge.command.assert_awaited_once_with(
            pickup.VIEW, SESSION, EPOCH, SAVE, SMUGGLER, HANDOFF_PAWN, source, drop.class_path,
            "place-quest", HANDOFF_QUEST,
            "17391.000000,-16852.000000,474.000000,3.000000,91.000000,-1.000000,1.000000,1.000000,1.000000",
            timeout=.2, update_status=False, skip_if_busy=True)
        await self._assert_quest_claim_survives_revisit(source, alternate, class_path=drop.class_path)

    async def _assert_quest_claim_survives_revisit(self, source, alternate, *, class_path=HANDOFF_CLASS, merge=None):
        self.host.last_game.update(map=SMUGGLER, pawns={"local": {"name": HANDOFF_PAWN}})
        row = {**HANDOFF, "class_path": class_path}
        self.host.last_game[native_loose_pickup.QUEST_SOURCES] = {source: row, alternate: row}
        self.host.last_seen = time.monotonic()
        frame = self.worker.quest_frame(self.host)
        self.assertEqual(frame, {"map": SMUGGLER, "epoch": EPOCH, "items": {source: row, alternate: row}})
        self.bridge.command.return_value = {**ITEM, "mode": 2, "quest": HANDOFF_QUEST}
        if merge:
            self.bridge.command.return_value.update(status="merged", merge=merge)
        request = pickup.target(EPOCH, source, class_path)
        claimed = await self.worker.claim(self.host, self.bridge, "host", request, OPERATION)
        self.assertEqual(claimed[native_loose_pickup.PROOF]["quest"], HANDOFF_QUEST)
        if merge:
            self.assertEqual(claimed[native_loose_pickup.PROOF]["stack_merge"], merge)
            self.assertEqual(claimed[native_loose_pickup.PROOF]["inventory_guid"], GUID)
            native_loose_pickup.validate_records(self.host.party, (OWNER, FRIEND))
        self.assertEqual(await self.worker.claim(self.host, self.bridge, "host", request, OPERATION), claimed)
        self.bridge.command.assert_awaited_once()
        self.assertEqual(self.worker.quest_frame(self.host)["items"], {alternate: row})
        self.host.zone_epoch = NEXT_EPOCH
        self.host.last_game[pickup.RESPAWN_REVISION] = 1
        self.bridge.command.side_effect = [
            pickup.PickupRefused("native_quest_placement_identity_unqualified"),
            {"revision": 1, "rows": {}},
            {"status": "retired"},
        ]
        await self.worker.refresh_respawns(self.host, self.bridge)
        self.assertEqual(self.worker.quest_frame(self.host)["items"], {alternate: row})
        with patch.object(pickup.time, "monotonic", return_value=time.monotonic() + 2):
            await self.worker.refresh_respawns(self.host, self.bridge)
        self.bridge.command.assert_awaited_with(
            pickup.VIEW, SESSION, NEXT_EPOCH, SAVE, SMUGGLER, HANDOFF_PAWN, source, class_path,
            "retire-quest-host", HANDOFF_QUEST, timeout=.25, update_status=False, skip_if_busy=True)
        with self.assertRaisesRegex(party.RuleError, "already_claimed"):
            await self.worker.claim(self.host, self.bridge, "host", pickup.target(NEXT_EPOCH, source, class_path), OTHER_OP)
        self.assertEqual(self.worker.quest_frame(self.host)["items"], {alternate: row})
        self.host.checkpoint_native.assert_not_awaited()

    async def test_unavailable_quest_census_is_distinct_from_a_complete_empty_visit(self):
        self.host.last_seen = time.monotonic()
        self.assertIsNone(self.worker.quest_frame(self.host))
        self.host.last_game[native_loose_pickup.QUEST_SOURCES] = {}
        self.assertEqual(self.worker.quest_frame(self.host), {"map": OBSERVATORY, "epoch": EPOCH, "items": {}})
        self.host.last_seen -= 2
        self.assertIsNone(self.worker.quest_frame(self.host))

    async def test_missing_quest_census_preserves_only_recent_unclaimed_sources_in_the_exact_visit(self):
        area = SMUGGLER
        alternate = HANDOFF_SOURCE.replace("_C_1", "_C_2")
        key = native_loose_pickup.QUEST_SOURCES
        game = self.host.last_game
        game.update(map=area, pawns={"local": {"name": HANDOFF_PAWN}})
        game[key] = {HANDOFF_STREAM: HANDOFF, alternate: HANDOFF}
        self.host.last_seen = 100.
        snapshots = gameplay_snapshot.HostSnapshots()

        def snapshot(base, frame):
            return snapshots.encode(OWNER, OWNER, base, {
                "zone_epoch": EPOCH, "zone": area, "viewer_role": "guest", "travel_in_progress": False,
                "gameplay": {native_loose_pickup.QUEST_FRAME: frame},
            }, field_updates=gameplay_snapshot.DEVICE_STATE_LEVEL)

        with patch.object(pickup.time, "monotonic", return_value=100.):
            frame = self.worker.quest_frame(self.host)
            self.assertEqual(frame["items"], game[key])
            revision = snapshot("", frame)[gameplay_snapshot.REVISION]

        del game[key]
        self.host.last_seen = 100.4
        with patch.object(pickup.time, "monotonic", return_value=100.4):
            retained = self.worker.quest_frame(self.host)
            self.assertEqual(retained, frame)
            delta = snapshot(revision, retained)
            self.assertEqual(delta[gameplay_snapshot.REVISION], revision)
            self.assertEqual(delta[gameplay_snapshot.DELTA], {"changed": {}, "removed": []})
            self.host.party[native_loose_pickup.STATE] = {HANDOFF_STREAM: {"mode": 2}}
            self.assertEqual(self.worker.quest_frame(self.host),
                             {"map": area, "epoch": EPOCH, "items": {alternate: HANDOFF}})
            with patch.dict(game, save_scope="9" * 32):
                self.assertIsNone(self.worker.quest_frame(self.host))
            game[key] = {}
            self.assertEqual(self.worker.quest_frame(self.host), {"map": area, "epoch": EPOCH, "items": {}})
            del game[key]
            self.assertEqual(self.worker.quest_frame(self.host), {"map": area, "epoch": EPOCH, "items": {}})

        game[key] = {alternate: HANDOFF}
        self.host.last_seen = 101.
        with patch.object(pickup.time, "monotonic", return_value=101.):
            self.assertEqual(self.worker.quest_frame(self.host)["items"], {alternate: HANDOFF})
        del game[key]
        self.host.last_seen = 102.6
        with patch.object(pickup.time, "monotonic", return_value=102.6):
            self.assertIsNone(self.worker.quest_frame(self.host))
            self.host.zone_epoch = NEXT_EPOCH
            self.assertIsNone(self.worker.quest_frame(self.host))

    async def test_streamed_quest_pickup_retries_the_same_press_after_host_visibility_returns(self):
        guest = f"Player_FP_C {HANDOFF_LEVEL}.Player_FP_C_1"
        self.host.last_game.update(map=SMUGGLER, pawns={"local": {"name": HANDOFF_PAWN},
                                                       "guest": {"name": guest}})
        self.host.native_recipients = lambda: {OWNER: {"pawn": guest, "connected": True}}
        self.host.last_game[native_loose_pickup.QUEST_SOURCES] = {HANDOFF_STREAM: HANDOFF}
        request = pickup.target(EPOCH, HANDOFF_STREAM, HANDOFF_CLASS)
        self.bridge.command.side_effect = [
            pickup.PickupRefused(pickup._QUEST_ROOM_HIDDEN),
            {**ITEM, "mode": 2, "quest": HANDOFF_QUEST},
        ]
        with self.assertRaisesRegex(party.RuleError, pickup.PENDING):
            await self.worker.claim(self.host, self.bridge, OWNER, request, OPERATION)
        self.assertTrue(self.worker.blocked(FRIEND, HANDOFF_STREAM))
        self.assertFalse(self.host.party.get(native_loose_pickup.STATE))
        self.host.queue_guest_save.assert_not_called()
        self.host.resident_bags = SimpleNamespace(pending=None)
        self.host.resident_placed_pickups = self.worker
        self.host.native_profile = None
        self.host.commit_checkpoint = AsyncMock(return_value=5)
        proposed = dict(self.host.party)
        self.assertEqual(await service.Host.checkpoint_native(self.host, self.bridge, proposed_party=proposed), 5)
        self.host.commit_checkpoint.assert_awaited_once_with(proposed, unleased_states=None, require_guest_frames=frozenset())
        self.bridge.command.assert_awaited_once()
        self.assertTrue(self.worker.blocked(FRIEND, HANDOFF_STREAM))
        self.worker.pending[OWNER].retry_at = 0
        await self.worker.reconcile(self.host, self.bridge)
        first = await self.worker.claim(self.host, self.bridge, OWNER, request, OPERATION)
        self.assertEqual(first[native_loose_pickup.PROOF]["quest"], HANDOFF_QUEST)
        self.assertEqual(self.bridge.command.await_count, 2)
        self.assertEqual(*self.bridge.command.await_args_list)
        self.assertFalse(self.worker.pending)

    async def test_hidden_quest_refusal_keeps_an_earlier_unverified_pickup_fenced(self):
        guest = f"Player_FP_C {HANDOFF_LEVEL}.Player_FP_C_1"
        self.host.last_game.update(map=SMUGGLER, pawns={"local": {"name": HANDOFF_PAWN},
                                                       "guest": {"name": guest}})
        self.host.native_recipients = lambda: {OWNER: {"pawn": guest, "connected": True}}
        self.host.resident_bags = SimpleNamespace(pending=None)
        self.host.resident_placed_pickups = self.worker
        request = pickup.target(EPOCH, HANDOFF_STREAM, HANDOFF_CLASS)
        self.bridge.command.side_effect = [LocalCommandReplyUnavailable(), pickup.PickupRefused(pickup._QUEST_ROOM_HIDDEN)]
        with self.assertRaisesRegex(party.RuleError, pickup.PENDING):
            await self.worker.claim(self.host, self.bridge, OWNER, request, OPERATION)
        self.worker.pending[OWNER].retry_at = 0
        await self.worker.reconcile(self.host, self.bridge)
        self.assertEqual(self.bridge.command.await_count, 2)
        with self.assertRaisesRegex(party.RuleError, pickup.PENDING):
            await service.Host.checkpoint_native(self.host, self.bridge, proposed_party=dict(self.host.party))

    async def test_lost_native_reply_blocks_only_conflicting_claims_and_replays_exact_operation(self):
        other = pickup.target(EPOCH, OTHER, CLASS)
        self.bridge.command.side_effect = [LocalCommandReplyUnavailable(), dict(ITEM, guid="B" * 32), ITEM]
        with self.assertRaisesRegex(party.RuleError, pickup.PENDING):
            await self.worker.claim(self.host, self.bridge, OWNER, self.request, OPERATION)
        self.assertEqual(self.worker.pending[OWNER].claim.operation, OPERATION)
        self.assertEqual(self.worker.frame(self.host)["items"], {})
        with self.assertRaisesRegex(party.RuleError, pickup.PENDING):
            await self.worker.claim(self.host, self.bridge, FRIEND, self.request, OTHER_OP)
        with self.assertRaisesRegex(party.RuleError, "operation_id_conflict"):
            await self.worker.claim(self.host, self.bridge, OWNER, other, OPERATION)
        with self.assertRaisesRegex(party.RuleError, pickup.PENDING):
            await self.worker.claim(self.host, self.bridge, OWNER, other, OTHER_OP)
        await self.worker.claim(self.host, self.bridge, FRIEND, other, OTHER_OP)
        self.assertEqual(self.worker.frame(self.host)["items"], {OTHER: CLASS})
        self.worker.pending[OWNER].retry_at = 0
        await self.worker.reconcile(self.host, self.bridge)
        self.assertFalse(self.worker.pending)
        self.assertEqual(self.worker.frame(self.host)["items"], {SOURCE: CLASS, OTHER: CLASS})
        self.assertEqual(self.bridge.command.await_args_list[0], self.bridge.command.await_args_list[2])
        self.assertEqual(self.host.guest_inventory_view_revision, 2)
        self.assertFalse(self.host.native_checkpoint_unsafe)
        self.host.checkpoint_native.assert_not_awaited()

    async def test_late_placed_pickup_keeps_the_rebound_guests_save(self):
        self.host.pending_guest_saves = {}
        self.host.queue_guest_save = lambda *args, **kwargs: service.Host.queue_guest_save(self.host, *args, **kwargs)
        game = self.host.last_game
        game["pawns"]["guest"].update(location=[1., 2., 3.], health=99.)
        target = pickup.target(EPOCH, STREAM_SOURCE, CLASS)
        self.bridge.command.side_effect = [LocalCommandReplyUnavailable(), {**ITEM, "mode": 2}]

        with self.assertRaisesRegex(party.RuleError, pickup.PENDING):
            await self.worker.claim(self.host, self.bridge, OWNER, target, OPERATION)
        self.assertTrue(self.worker.checkpoint_pending)
        self.assertEqual(self.worker.frame(self.host)["items"], {})

        self.host.last_game = dict(game, pawns={**game["pawns"], "guest":
            {"name": pawn(3), "location": [4., 5., 6.], "health": 80.}})
        self.host.native_recipients = lambda: {OWNER: {"pawn": pawn(3), "connected": True}}
        self.host.queue_guest_save(OWNER, pawn(3))
        rebound = self.host.pending_guest_saves[OWNER]
        self.worker.pending[OWNER].retry_at = 0

        await self.worker.reconcile(self.host, self.bridge)
        self.assertEqual(self.host.pending_guest_saves[OWNER], rebound)
        self.assertEqual(self.worker.frame(self.host)["items"], {STREAM_SOURCE: CLASS})
        self.assertFalse(self.worker.checkpoint_pending)
        self.assertEqual(self.bridge.command.await_args_list[0], self.bridge.command.await_args_list[1])
        self.assertEqual(len(self.host.party["receipts"][OWNER]), 1)
        self.host.checkpoint_native.assert_not_awaited()

        # An explicit checkpoint must be able to capture the same detached
        # save against the replacement pawn, using that pawn's current state.
        slot = "SFCoop_" + "A" * 32
        self.host.native_profile = object()
        self.bridge.command.side_effect = None
        self.bridge.command.return_value = {
            **self.host.last_game, "native_guest_save_retained_frames": {
                OWNER: {"map": OBSERVATORY, "pawn": pawn(3), "slot": slot, "health": 80.},
            },
        }
        with (patch.object(service.native_host_save, "new_slot", return_value=slot),
              patch.object(service.native_host_save, "record", return_value={"slot": slot}) as record):
            save = await service.Host.capture_retained_guest_save(self.host, self.bridge, OWNER, OBSERVATORY)
        record.assert_called_once_with(self.host.native_profile, slot, OBSERVATORY, flush=True)
        self.assertEqual(save, {"map": OBSERVATORY, "location": [4., 5., 6.], "health": 80.,
                                "native_guest_save": {"slot": slot, "character_id": OWNER}})

    async def test_retry_rotates_between_pending_owners(self):
        self.bridge.command.side_effect = [LocalCommandReplyUnavailable(), LocalCommandReplyUnavailable(),
                                           LocalCommandReplyUnavailable(), dict(ITEM, guid="B" * 32), ITEM]
        for owner, source, operation in ((OWNER, SOURCE, OPERATION), (FRIEND, OTHER, OTHER_OP)):
            with self.assertRaisesRegex(party.RuleError, pickup.PENDING):
                await self.worker.claim(self.host, self.bridge, owner, pickup.target(EPOCH, source, CLASS), operation)
            self.worker.pending[owner].retry_at = 0
        await self.worker.reconcile(self.host, self.bridge)
        self.worker.pending[OWNER].retry_at = 0
        await self.worker.reconcile(self.host, self.bridge)
        self.assertEqual(self.worker.frame(self.host)["items"], {OTHER: CLASS})
        await self.worker.reconcile(self.host, self.bridge)
        first, second, retry_first, retry_second, final = self.bridge.command.await_args_list
        self.assertEqual(first, retry_first)
        self.assertEqual(second, retry_second)
        self.assertEqual(first, final)
        self.assertFalse(self.worker.pending)

    async def test_unacknowledged_receipt_reserves_its_native_cache_slot(self):
        self.bridge.command.side_effect = [LocalCommandReplyUnavailable(), dict(ITEM, guid="B" * 32), ITEM]
        with self.assertRaisesRegex(party.RuleError, pickup.PENDING):
            await self.worker.claim(self.host, self.bridge, OWNER, self.request, OPERATION)
        entry = self.worker.pending[OWNER]
        self.worker._dispatch_index = entry.dispatch_index + pickup._NATIVE_RECEIPT_CAPACITY - 2
        await self.worker.claim(self.host, self.bridge, FRIEND, pickup.target(EPOCH, OTHER, CLASS), OTHER_OP)
        self.assertTrue(self.worker.blocked("host", STREAM_SOURCE))
        entry.retry_at = 0
        await self.worker.reconcile(self.host, self.bridge)
        self.assertFalse(self.worker.blocked("host", STREAM_SOURCE))

    async def test_checkpoint_proposal_cannot_omit_a_recovering_pickup(self):
        self.host.resident_bags = SimpleNamespace(pending=None)
        self.host.resident_placed_pickups = SimpleNamespace(checkpoint_pending=True, reconcile=AsyncMock())
        with self.assertRaisesRegex(party.RuleError, pickup.PENDING):
            await service.Host.checkpoint_native(self.host, self.bridge, proposed_party=dict(self.host.party))
        self.host.resident_placed_pickups.reconcile.assert_not_called()

    async def test_refusals_do_not_change_inventory_or_stick_a_checkpoint_fence(self):
        self.bridge.command.side_effect = [LocalCommandNotSubmitted(),
                                           pickup.PickupRefused("native_placed_pickup_source_unavailable"), ITEM]
        for reason in ("bridge_busy", "source_unavailable"):
            with self.assertRaisesRegex(party.RuleError, reason):
                await self.worker.claim(self.host, self.bridge, OWNER, self.request, OPERATION)
            self.assertFalse(self.worker.pending)
            self.assertEqual(self.worker.frame(self.host)["items"], {})
        result = await self.worker.claim(self.host, self.bridge, "host", self.request, OTHER_OP)
        self.assertNotIn(native_inventory_grant.PICKUP, result)
        self.assertTrue(self.host.pending_host_save)
        self.assertFalse(self.host.native_checkpoint_unsafe)
        self.host.queue_guest_save.assert_not_called()
        self.host.checkpoint_native.assert_not_awaited()

    async def test_host_retries_an_unsubmitted_press_without_repeating_the_input(self):
        press = (SAVE, OBSERVATORY, pawn(0), SOURCE, CLASS, 1, False)
        self.host.resident_placed_inputs = deque(maxlen=8)
        self.host.resident_placed_pickups = self.worker
        self.bridge.input_namespace = uuid.uuid4()
        self.bridge.resident_placed_pickup_presses = Mock(side_effect=[(press,), ()])
        self.bridge.command.side_effect = [LocalCommandNotSubmitted(), ITEM]
        with patch.object(self.worker, "refresh_respawns", AsyncMock()):
            await service.Host.service_resident_placed_pickups(self.host, self.bridge)
            self.assertEqual(tuple(self.host.resident_placed_inputs), ((EPOCH, press),))
            await service.Host.service_resident_placed_pickups(self.host, self.bridge)
        self.assertEqual(self.bridge.command.await_args_list[0], self.bridge.command.await_args_list[1])
        self.assertFalse(self.host.resident_placed_inputs)
        self.assertTrue(self.host.pending_host_save)

    async def test_unverified_mutation_keeps_pending_until_exact_receipt_or_visit_loss(self):
        self.bridge.command.side_effect = [
            pickup.PickupRefused("mutation_unverified_placed_pickup_retirement"),
            LocalCommandNotSubmitted(),
        ]
        with self.assertRaisesRegex(party.RuleError, pickup.PENDING):
            await self.worker.claim(self.host, self.bridge, OWNER, self.request, OPERATION)
        self.worker.pending[OWNER].retry_at = 0
        await self.worker.reconcile(self.host, self.bridge)
        self.assertEqual(self.worker.pending[OWNER].claim.operation, OPERATION)
        self.assertFalse(self.host.native_checkpoint_unsafe)
        self.assertEqual(self.worker.frame(self.host)["items"], {})
        self.host.zone_epoch = NEXT_EPOCH
        await self.worker.reconcile(self.host, self.bridge)
        self.assertFalse(self.worker.pending)
        self.assertEqual(self.bridge.command.await_count, 2)
        self.host.queue_guest_save.assert_not_called()


class GuestViewTests(unittest.IsolatedAsyncioTestCase):
    async def test_new_stock_connection_restores_confirmed_pickup_state_in_the_same_visit(self):
        scope = SESSION, EPOCH, OBSERVATORY, pawn(1)
        frame = {"session": SESSION, "epoch": EPOCH, "map": OBSERVATORY,
                 "items": {SOURCE: CLASS, STREAM_SOURCE: CLASS}}
        available = {**frame, "items": {}, "replenished": {STREAM_SOURCE: CLASS}}
        sparse = {**frame, "items": {}}
        command = AsyncMock(side_effect=[
            {"status": "retired"}, {"status": "retired"}, {"status": "replenished"},
            {"status": "retired"}, {"status": "replenished"},
        ])
        bridge = SimpleNamespace(command=command)
        client = service.Client(Mock(), SimpleNamespace(address=("127.0.0.1", 7780)), {"native_zones": True}, bridge)
        client.host_session, client.zone_epoch, client.expected_zone = scope[:3]
        client.stock_interaction_scope = lambda: scope
        connected = {"state": "connected", "map": OBSERVATORY, "save_scope": SAVE, "sequence": 4}
        client._complete_game_link(connected)
        view = pickup.GuestView()
        await view.project(client, frame)
        await view.project(client, available)
        await view.project(client, sparse)
        self.assertEqual(view.hidden, {SOURCE: CLASS})
        self.assertEqual(command.await_count, 3)

        client._complete_game_link({**connected, "sequence": 6})
        await view.project(client, sparse)
        await view.project(client, sparse)
        self.assertEqual([(entry.args[6], entry.args[8]) for entry in command.await_args_list], [
            (SOURCE, "retire"), (STREAM_SOURCE, "retire"), (STREAM_SOURCE, "replenish"),
            (SOURCE, "retire"), (STREAM_SOURCE, "replenish"),
        ])
        self.assertFalse(await view.restore(client, scope, SOURCE, CLASS))
        self.assertFalse(await view.retire(client, scope, STREAM_SOURCE, CLASS))
        self.assertEqual(view.hidden, {SOURCE: CLASS})

    async def test_join_between_placement_and_receipt_discards_the_old_native_lease(self):
        scope = SESSION, EPOCH, SMUGGLER, HANDOFF_PAWN
        frame = {"map": SMUGGLER, "epoch": EPOCH, "items": {HANDOFF_SOURCE: HANDOFF}}

        async def place(*args, **options):
            if command.await_count == 1:
                client.stock_join_generation += 1
                return {"status": "placed", "lease": 4}
            return {"status": "placed", "lease": 5}

        command = AsyncMock(side_effect=place)
        client = SimpleNamespace(bridge=SimpleNamespace(command=command), stock_join_generation=1,
                                 stock_interaction_scope=lambda: scope, last_game={"save_scope": SAVE},
                                 gameplay_seen=time.monotonic(), gameplay={native_loose_pickup.QUEST_FRAME: frame})
        view = pickup.GuestView()
        await view.project_authored_quests(client, frame, scope)
        self.assertFalse(view._quest_placements)
        await view.project_authored_quests(client, frame, scope)
        self.assertEqual(view._quest_placements[HANDOFF_SOURCE][2], 5)
        self.assertEqual([entry.args[8] for entry in command.await_args_list], ["place-quest", "place-quest"])

    async def test_guest_retries_an_unsubmitted_claim_with_its_original_operation(self):
        scope = SESSION, EPOCH, OBSERVATORY, pawn(1)
        claim = {"actor": CASH_SOURCE, "class_path": SMALL_STACK.class_path, "epoch": EPOCH,
                 "owner": OWNER, "wallet_credit": CASH["cash"]}
        client = SimpleNamespace(
            _same_stock_input_visit=Mock(return_value=True), suspended=False,
            stock_interaction_scope=lambda: scope, stock_pickup_slots=asyncio.Semaphore(2),
            invite={"character_id": OWNER}, control=Mock(),
            resident_placed_pickup_view=Mock(spec=pickup.GuestView, retire=AsyncMock()),
            placed_pickup_frame=Mock(return_value=None),
            gameplay_action=AsyncMock(side_effect=[party.RuleError(pickup.BRIDGE_BUSY),
                                                  {native_loose_pickup.PROOF: claim}]),
        )
        client.request_resident_stock_outcome = service.Client.request_resident_stock_outcome.__get__(client)
        value = pickup.target(EPOCH, CASH_SOURCE, SMALL_STACK.class_path)
        await service.Client.finish_resident_placed_pickup(client, scope, SAVE, OPERATION, value)
        self.assertEqual(client.gameplay_action.await_args_list[0], client.gameplay_action.await_args_list[1])
        client.resident_placed_pickup_view.retire.assert_awaited_once_with(client, scope, CASH_SOURCE, SMALL_STACK.class_path)

    async def test_guest_presentation_keeps_auto_equip_distinct_from_nearby_pickup(self):
        scope = SESSION, EPOCH, OBSERVATORY, pawn(1)
        bridge = SimpleNamespace(command=AsyncMock(return_value={"status": "added"}))
        client = SimpleNamespace(bridge=bridge, stock_interaction_scope=lambda: scope, last_game={"save_scope": SAVE},
                                 invite={"character_id": OWNER})
        view = pickup.GuestView()
        for source, verb in ((SOURCE, "apply-auto"), (OTHER, "apply")):
            claim = {"actor": source, "class_path": CLASS, "map": OBSERVATORY, "epoch": EPOCH, "owner": OWNER}
            result = await view.present_claim(client, scope, claim, inventory=(GUID, CLASS, TEXT, "-"),
                                              auto_equip=source == SOURCE)
            self.assertEqual(result, {"pickup_inventory_result": "added"})
            self.assertEqual(bridge.command.await_args.args[8], verb)

    async def test_streamed_replenishment_restores_only_the_matching_source_and_late_inventory(self):
        scope = SESSION, EPOCH, OBSERVATORY, pawn(1)
        frame = {"session": SESSION, "epoch": EPOCH, "map": OBSERVATORY, "items": {STREAM_SOURCE: CLASS, SOURCE: CLASS}}
        bridge = SimpleNamespace(command=AsyncMock(side_effect=[{"status": "retired"}, {"status": "retired"},
                                                                  {"status": "replenished"}, {"status": "added"}]))
        client = SimpleNamespace(bridge=bridge, stock_interaction_scope=lambda: scope, last_game={"save_scope": SAVE},
                                 invite={"character_id": OWNER})
        view = pickup.GuestView()
        await view.project(client, frame)
        available = {**frame, "items": {SOURCE: CLASS}, "replenished": {STREAM_SOURCE: CLASS, SOURCE: CLASS}}
        await view.project(client, {**available, "epoch": NEXT_EPOCH})
        self.assertEqual(view.hidden, {STREAM_SOURCE: CLASS, SOURCE: CLASS})
        await view.project(client, available)
        await view.project(client, dict(available))
        self.assertEqual(view.hidden, {SOURCE: CLASS})
        self.assertFalse(await view.retire(client, scope, STREAM_SOURCE, CLASS))
        claim = {"actor": STREAM_SOURCE, "class_path": CLASS, "map": OBSERVATORY, "epoch": EPOCH, "owner": OWNER}
        self.assertEqual(await view.present_claim(client, scope, claim, inventory=(GUID, CLASS, TEXT, "-")),
                         {"pickup_inventory_result": "added"})
        self.assertEqual([(call.args[6], call.args[8]) for call in bridge.command.await_args_list],
                         [(STREAM_SOURCE, "retire"), (SOURCE, "retire"), (STREAM_SOURCE, "replenish"),
                          (STREAM_SOURCE, "apply-inventory")])
        self.assertEqual(view.hidden, {SOURCE: CLASS})

    async def test_omitted_replenishment_does_not_turn_a_restore_retry_into_retirement(self):
        scope = SESSION, EPOCH, OBSERVATORY, pawn(1)
        frame = {"session": SESSION, "epoch": EPOCH, "map": OBSERVATORY, "items": {STREAM_SOURCE: CLASS}}
        available = {**frame, "items": {}, "replenished": {STREAM_SOURCE: CLASS}}
        omitted = {**frame, "items": {}}
        bridge = SimpleNamespace(command=AsyncMock(side_effect=[
            {"status": "retired"}, LocalCommandNotSubmitted("busy"),
            {"status": "replenished"}, {"status": "retired"},
        ]))
        client = SimpleNamespace(bridge=bridge, stock_interaction_scope=lambda: scope, last_game={"save_scope": SAVE})
        view = pickup.GuestView()
        with patch.object(pickup, "time", SimpleNamespace(monotonic=lambda: now)):
            now = 100.
            await view.project(client, frame)
            await view.project(client, available)
            now += pickup._VIEW_RETRY_SECONDS + .1
            await view.project(client, omitted)
            self.assertFalse(await view.retire(client, scope, STREAM_SOURCE, CLASS))
            self.assertNotIn(STREAM_SOURCE, view.hidden)
            await view.project(client, dict(frame))
        self.assertEqual(view.hidden, {STREAM_SOURCE: CLASS})
        self.assertEqual([call.args[8] for call in bridge.command.await_args_list],
                         ["retire", "replenish", "replenish", "retire"])

    async def test_busy_background_pickup_retries_the_current_outcome_without_backoff(self):
        scope = SESSION, EPOCH, OBSERVATORY, pawn(1)
        retired = {"session": SESSION, "epoch": EPOCH, "map": OBSERVATORY, "items": {STREAM_SOURCE: CLASS, SOURCE: CLASS}}
        restored = {**retired, "items": {SOURCE: CLASS}, "replenished": {STREAM_SOURCE: CLASS}}
        bridge = SimpleNamespace(command=AsyncMock(side_effect=[
            LocalCommandDeferred(), {"status": "replenished"}, {"status": "retired"},
        ]))
        client = SimpleNamespace(bridge=bridge, stock_interaction_scope=lambda: scope, last_game={"save_scope": SAVE})
        view = pickup.GuestView()
        with patch.object(pickup.time, "monotonic", return_value=100.):
            await view.project(client, retired)
            bridge.command.assert_awaited_once()
            self.assertFalse(view.retry_at)
            await view.project(client, restored)
        self.assertEqual([(call.args[6], call.args[8]) for call in bridge.command.await_args_list],
                         [(STREAM_SOURCE, "retire"), (STREAM_SOURCE, "replenish"), (SOURCE, "retire")])
        self.assertTrue(all(call.kwargs["skip_if_busy"] for call in bridge.command.await_args_list))
        self.assertEqual(view.hidden, {SOURCE: CLASS})

    async def test_new_retirement_rechecks_visibility_when_restore_reply_was_lost(self):
        scope = SESSION, EPOCH, OBSERVATORY, pawn(1)
        frame = {"session": SESSION, "epoch": EPOCH, "map": OBSERVATORY, "items": {STREAM_SOURCE: CLASS}}
        bridge = SimpleNamespace(command=AsyncMock(side_effect=[
            {"status": "retired"}, LocalCommandReplyUnavailable(), {"status": "retired"},
        ]))
        client = SimpleNamespace(bridge=bridge, stock_interaction_scope=lambda: scope, last_game={"save_scope": SAVE})
        view = pickup.GuestView()

        await view.project(client, frame)
        await view.project(client, {**frame, "items": {}, "replenished": {STREAM_SOURCE: CLASS}})
        await view.project(client, dict(frame))

        self.assertEqual(view.hidden, {STREAM_SOURCE: CLASS})
        self.assertEqual([call.args[8] for call in bridge.command.await_args_list], ["retire", "replenish", "retire"])

    async def test_late_join_retires_streamed_cash_without_hiding_the_persistent_twin(self):
        scope = SESSION, NEXT_EPOCH, OBSERVATORY, pawn(1)
        bridge = SimpleNamespace(command=AsyncMock(return_value={"status": "retired"}))
        client = SimpleNamespace(bridge=bridge, stock_interaction_scope=lambda: scope, last_game={"save_scope": SAVE})
        view = pickup.GuestView()
        frame = {"session": SESSION, "epoch": NEXT_EPOCH, "map": OBSERVATORY,
                 "items": {STREAM_CASH_SOURCE: SMALL_STACK.class_path}}

        await view.project(client, {**frame, "epoch": EPOCH})
        bridge.command.assert_not_awaited()
        await view.project(client, frame)
        await view.project(client, dict(frame))

        bridge.command.assert_awaited_once_with(
            pickup.VIEW, SESSION, NEXT_EPOCH, SAVE, OBSERVATORY, pawn(1), STREAM_CASH_SOURCE,
            SMALL_STACK.class_path, "retire", timeout=1.5, update_status=False, skip_if_busy=True)
        self.assertNotIn(CASH_SOURCE, view.confirmed)

    async def test_stock_mushroom_projection_encodes_a_claimable_exact_pose(self):
        area = CROSSROADS
        level = f"{area}.{area.rsplit('/', 1)[-1]}:PersistentLevel"
        patch = f"{level}.MushroomPatch_BP_C_1"
        actor_class = "Item_BrownMushroom_C"
        item_class = f"/Game/Classes/Items/Item_BrownMushroom.{actor_class}"
        local_pawn = f"Player_FP_C {level}.Player_FP_C_1"
        replica = f"{actor_class} {level}.{actor_class}_9"
        row = native_mushrooms.parse(
            ("native-mushroom", area, patch, GUID, f"{level}.{actor_class}_5", item_class, "1",
             "-15433.56", "1330.46", "-202.35", "0", "-92.5", "0", "1.02", "1.02", "1.02"),
            "hosting", area,
        )
        game = {"map": area, "state": "connected", "save_scope": SAVE,
                "pawns": {"local": {"name": local_pawn, "location": [-15434, 1330, -198]}}}
        frame = {"map": area, "epoch": EPOCH, "items": {row["id"]: row}}
        metadata = f"{SESSION}@{EPOCH}@{SAVE}@{local_pawn}"

        def apply(action, requested_map, epoch, scope, encoded, *, timeout):
            self.assertEqual(encoded.split("|"), [
                row["id"], item_class, "carry", "-15433.56", "1330.46", "-202.35", "0.0", "-92.5", "0.0",
                "1.02", "1.02", "1.02", "1",
            ])
            request = ("1", action, requested_map, epoch, scope, encoded)
            body = (native_world_loot.FRAME_REPLY, "1", "1", "connected", area, local_pawn, epoch, "accepted", "-")
            proof = (native_world_loot.ROW, area, epoch, row["id"], local_pawn, replica, "0", item_class)
            return native_world_loot.parse_frame_reply("\t".join(body) + "\n" + "\t".join(proof) + "\n", request)

        bridge = SimpleNamespace(command=AsyncMock(side_effect=apply))
        projection = native_world_loot.Projection()
        snapshot = await projection.sync(
            bridge, game, {}, SESSION, EPOCH, active=True, resident=metadata, mushroom_frame=frame,
        )
        self.assertEqual(snapshot[native_world_loot.KEY][row["id"]]["actor"], replica)
        target = pickup.target(EPOCH, native_mushrooms.placed_source(patch, GUID), item_class)
        self.assertEqual(projection.claim_target(snapshot, (projection.epoch, row["id"], 1)),
                         (native_mushrooms.CLAIM, target))

    async def test_dead_drop_placement_requires_current_visit_and_cannot_revive_claimed_source(self):
        drop = native_dead_drop.FLOOD_TOWN_DROP
        local = f"Player_FP_C {drop.world}:PersistentLevel.Player_FP_C_1"
        scope = SESSION, EPOCH, drop.map, local
        bridge = SimpleNamespace(command=AsyncMock(side_effect=[{"status": "placed"}, {"status": "retired"}]))
        client = SimpleNamespace(bridge=bridge, stock_interaction_scope=lambda: scope, last_game={"save_scope": SAVE},
                                 gameplay_seen=time.monotonic())
        view = pickup.GuestView()
        await view.project_quest(client, drop.frame(NEXT_EPOCH, DROP_POSE), scope)
        bridge.command.assert_not_awaited()
        await view.project_quest(client, drop.frame(EPOCH, DROP_POSE), scope)
        await view.project_quest(client, drop.frame(EPOCH, DROP_POSE), scope)
        bridge.command.assert_awaited_once_with(
            pickup.VIEW, SESSION, EPOCH, SAVE, drop.map, local, drop.occurrence, drop.class_path, "place",
            "17391.000000,-16852.000000,474.000000,3.000000,91.000000,-1.000000,1.000000,1.000000,1.000000",
            timeout=1.5, update_status=False, skip_if_busy=True)
        scope = SESSION, NEXT_EPOCH, drop.map, local
        await view.project(client, {"session": SESSION, "epoch": NEXT_EPOCH, "map": drop.map,
                                    "items": {drop.occurrence: drop.class_path}})
        await view.project_quest(client, drop.frame(NEXT_EPOCH, DROP_POSE), scope)
        self.assertEqual(bridge.command.await_count, 2)
        self.assertEqual(view.hidden, {drop.occurrence: drop.class_path})

    async def test_busy_dead_drop_retries_immediately_without_counting_as_projected(self):
        drop = native_dead_drop.FLOOD_TOWN_DROP
        pawn_name = f"Player_FP_C {drop.world}:PersistentLevel.Player_FP_C_1"
        scope = SESSION, EPOCH, drop.map, pawn_name
        frame = drop.frame(EPOCH, DROP_POSE)
        bridge = SimpleNamespace(command=AsyncMock(side_effect=[LocalCommandDeferred(), {"status": "placed"}]))
        client = SimpleNamespace(bridge=bridge, stock_interaction_scope=lambda: scope, last_game={"save_scope": SAVE},
                                 gameplay_seen=100.)
        view = pickup.GuestView()
        with patch.object(pickup.time, "monotonic", return_value=100.):
            await view.project_quest(client, frame, scope)
            self.assertIsNone(view._quest_view)
            await view.project_quest(client, frame, scope)
            await view.project_quest(client, frame, scope)
        self.assertEqual(bridge.command.await_count, 2)
        self.assertEqual(view._quest_view, (100., DROP_POSE))

    async def test_busy_authored_quest_projection_uses_the_next_current_frame(self):
        scope = SESSION, EPOCH, SMUGGLER, HANDOFF_PAWN
        key = native_loose_pickup.QUEST_FRAME
        second = HANDOFF_SOURCE.replace("_C_1", "_C_2")
        initial = {"map": SMUGGLER, "epoch": EPOCH, "items": {HANDOFF_SOURCE: HANDOFF, second: HANDOFF}}
        moved = {**HANDOFF, "transform": {**DROP_POSE, "position": [1, 2, 3]}}
        updated = {**initial, "items": {HANDOFF_SOURCE: moved}}
        bridge = SimpleNamespace(command=AsyncMock(side_effect=[LocalCommandDeferred(), {"status": "placed", "lease": 4}]))
        client = SimpleNamespace(bridge=bridge, stock_interaction_scope=lambda: scope, last_game={"save_scope": SAVE},
                                 gameplay_seen=100., gameplay={key: initial})
        view = pickup.GuestView()
        with patch.object(pickup.time, "monotonic", return_value=100.):
            await view.project_authored_quests(client, initial, scope)
            bridge.command.assert_awaited_once()
            self.assertFalse(view._quest_attempts)
            client.gameplay[key] = updated
            await view.project_authored_quests(client, updated, scope)
        self.assertEqual(view._quest_placements, {HANDOFF_SOURCE: (moved, 100., 4)})
        self.assertEqual(bridge.command.await_count, 2)

    async def test_generic_quest_view_retries_transient_then_clears_once_after_confirmed_claim(self):
        scope = SESSION, EPOCH, SMUGGLER, HANDOFF_PAWN
        frame = {"map": SMUGGLER, "epoch": EPOCH, "items": {HANDOFF_SOURCE: HANDOFF}}
        bridge = SimpleNamespace(command=AsyncMock(side_effect=[
            LocalCommandNotSubmitted(), {"status": "placed"}, {"status": "cleared"},
        ]))
        client = SimpleNamespace(bridge=bridge, stock_interaction_scope=lambda: scope, last_game={"save_scope": SAVE},
                                 gameplay_seen=100., gameplay={native_loose_pickup.QUEST_FRAME: frame})
        view = pickup.GuestView()
        with patch.object(pickup.time, "monotonic", return_value=100.):
            await view.project_authored_quests(client, {**frame, "epoch": NEXT_EPOCH}, scope)
            bridge.command.assert_not_awaited()
            await view.project_authored_quests(client, frame, scope)
            await view.project_authored_quests(client, frame, scope)
            self.assertNotIn(HANDOFF_SOURCE, view._quest_placements)
            bridge.command.assert_awaited_once()
        with patch.object(pickup.time, "monotonic", return_value=100.5):
            await view.project_authored_quests(client, frame, scope)
            await view.project_authored_quests(client, None, scope)
            self.assertEqual(view._quest_placements[HANDOFF_SOURCE][0], HANDOFF)
            self.assertEqual(bridge.command.await_count, 2)
        with patch.object(pickup.time, "monotonic", return_value=101.):
            view.confirmed[HANDOFF_SOURCE] = HANDOFF_CLASS
            await view.project_authored_quests(client, frame, scope)
            await view.project_authored_quests(client, frame, scope)
            bridge.command.assert_awaited_with(
                pickup.VIEW, SESSION, EPOCH, SAVE, SMUGGLER, HANDOFF_PAWN, HANDOFF_SOURCE, HANDOFF_CLASS,
                "clear-quest", HANDOFF_QUEST, timeout=.2, update_status=False, skip_if_busy=True)
            self.assertEqual(bridge.command.await_count, 3)
            self.assertFalse(view._quest_placements)

    async def test_full_quest_roster_stays_visible_with_a_busy_game_bridge(self):
        scope = SESSION, EPOCH, SMUGGLER, HANDOFF_PAWN
        sources = [f"{HANDOFF_LEVEL}.Case_HandOff_01_C_{i}" for i in range(1, native_loose_pickup.RESIDENT_QUEST_LIMIT + 1)]
        frame = {"map": SMUGGLER, "epoch": EPOCH, "items": dict.fromkeys(sources, HANDOFF)}
        clock = 100.
        expires = {}
        tokens = {}
        placements = []

        async def command(_action, *_scope, **options):
            source, _, verb, *args = _scope[5:]
            clock_step(.05)
            if verb == "place-quest":
                placements.append(source)
                token = len(placements)
                tokens[token] = source
                expires[source] = clock + 2.5
                return {"status": "placed", "lease": token}
            self.assertEqual(verb, "renew-quests")
            renewed = []
            batch = args[0].split(",")
            self.assertLessEqual(len(batch), 32)
            for token in map(int, batch):
                source = tokens[token]
                if expires[source] > clock:
                    expires[source] = clock + 2.5
                    renewed.append(token)
            return {"status": "renewed", "leases": renewed}

        def clock_step(delta):
            nonlocal clock
            clock += delta

        bridge = SimpleNamespace(command=AsyncMock(side_effect=command))
        client = SimpleNamespace(bridge=bridge, stock_interaction_scope=lambda: scope, last_game={"save_scope": SAVE},
                                 gameplay_seen=clock, gameplay={native_loose_pickup.QUEST_FRAME: frame})
        view = pickup.GuestView()
        with patch.object(pickup.time, "monotonic", side_effect=lambda: clock):
            for _ in range(len(sources) // 4 + 12):
                client.gameplay_seen = clock
                await view.project_authored_quests(client, frame, scope)
                clock_step(.25)
                if len(expires) == len(sources):
                    self.assertTrue(all(expiry > clock for expiry in expires.values()))
        self.assertEqual(len(expires), len(sources))
        self.assertCountEqual(placements, sources)

    async def test_busy_quest_renewal_yields_once_then_renews_before_new_placement(self):
        scope = SESSION, EPOCH, SMUGGLER, HANDOFF_PAWN
        key = native_loose_pickup.QUEST_FRAME
        extra = HANDOFF_SOURCE.replace("_C_1", "_C_2")
        first = {"map": SMUGGLER, "epoch": EPOCH, "items": {HANDOFF_SOURCE: HANDOFF}}
        second = {**first, "items": {HANDOFF_SOURCE: HANDOFF, extra: HANDOFF}}
        bridge = SimpleNamespace(command=AsyncMock(side_effect=[
            {"status": "placed", "lease": 4}, LocalCommandDeferred(),
            {"status": "renewed", "leases": [4]}, {"status": "placed", "lease": 5},
        ]))
        client = SimpleNamespace(bridge=bridge, stock_interaction_scope=lambda: scope, last_game={"save_scope": SAVE},
                                 gameplay_seen=100., gameplay={key: first})
        view = pickup.GuestView()
        with patch.object(pickup.time, "monotonic", return_value=100.) as clock:
            await view.project_authored_quests(client, first, scope)
            clock.return_value = 101.
            client.gameplay[key] = second
            await view.project_authored_quests(client, second, scope)
            self.assertEqual(view._quest_placements, {HANDOFF_SOURCE: (HANDOFF, 100., 4)})
            await view.project_authored_quests(client, second, scope)
        self.assertEqual(view._quest_placements, {HANDOFF_SOURCE: (HANDOFF, 101., 4), extra: (HANDOFF, 101., 5)})
        self.assertEqual([call.args[8] for call in bridge.command.await_args_list],
                         ["place-quest", pickup.QUEST_RENEW, pickup.QUEST_RENEW, "place-quest"])

    async def test_quest_renewals_skip_claims_and_moves_after_an_earlier_batch(self):
        scope = SESSION, EPOCH, SMUGGLER, HANDOFF_PAWN
        key = native_loose_pickup.QUEST_FRAME
        sources = [f"{HANDOFF_LEVEL}.Case_HandOff_01_C_{index:02d}" for index in range(1, 37)]
        frame = {"map": SMUGGLER, "epoch": EPOCH, "items": dict.fromkeys(sources, HANDOFF)}
        removed, moved, confirmed, unchanged = sources[32:36]
        newer = {**frame, "items": {
            source: ({**HANDOFF, "transform": {**DROP_POSE, "position": [1, 2, 3]}}
                     if source == moved else {**HANDOFF}) for source in sources if source != removed
        }}
        view = pickup.GuestView()
        batches = []

        async def command(*args, **options):
            verb = args[8]
            if verb == "place-quest":
                return {"status": "placed", "lease": sources.index(args[6]) + 1}
            if verb == "clear-quest":
                return {"status": "cleared"}
            self.assertEqual(verb, "renew-quests")
            leases = list(map(int, args[9].split(",")))
            batches.append(leases)
            if len(batches) == 1:
                client.gameplay[key] = newer
                view.confirmed[confirmed] = HANDOFF_CLASS
            return {"status": "renewed", "leases": leases}

        bridge = SimpleNamespace(command=AsyncMock(side_effect=command))
        client = SimpleNamespace(bridge=bridge, stock_interaction_scope=lambda: scope, last_game={"save_scope": SAVE},
                                 gameplay_seen=100., gameplay={key: frame})
        read_frame = lambda: client.gameplay[key]
        with patch.object(pickup.time, "monotonic", return_value=100.) as clock:
            for index in range(len(sources) // 4):
                clock.return_value = 100 + index * .01
                client.gameplay_seen = clock.return_value
                await view.project_authored_quests(client, frame, scope, read_frame=read_frame)
            self.assertEqual(set(view._quest_placements), set(sources))
            self.assertFalse(batches)

            clock.return_value = 101.
            client.gameplay_seen = clock.return_value
            await view.project_authored_quests(client, frame, scope, read_frame=read_frame)
            self.assertEqual(batches, [list(range(1, 33)), [36]])
            self.assertEqual(view._quest_placements[unchanged][1:], (101., 36))

            bridge.command.reset_mock()
            await view.project_authored_quests(client, newer, scope, read_frame=read_frame)
            self.assertCountEqual([(call.args[6], call.args[8]) for call in bridge.command.await_args_list],
                                  [(removed, "clear-quest"), (moved, "place-quest"), (confirmed, "clear-quest")])
            self.assertEqual(view._quest_placements[moved][0], newer["items"][moved])
            self.assertNotIn(removed, view._quest_placements)
            self.assertNotIn(confirmed, view._quest_placements)

    async def test_terminal_quest_refusal_does_not_retry_the_same_actor_and_pose(self):
        scope = SESSION, EPOCH, SMUGGLER, HANDOFF_PAWN
        frame = {"map": SMUGGLER, "epoch": EPOCH, "items": {HANDOFF_SOURCE: HANDOFF}}
        bridge = SimpleNamespace(command=AsyncMock(side_effect=[
            pickup.PickupRefused("native_quest_placement_retired"), {"status": "placed"},
        ]))
        client = SimpleNamespace(bridge=bridge, stock_interaction_scope=lambda: scope,
                                 last_game={"save_scope": SAVE}, gameplay_seen=100.,
                                 gameplay={native_loose_pickup.QUEST_FRAME: frame})
        view = pickup.GuestView()
        with patch.object(pickup.time, "monotonic", return_value=100.):
            await view.project_authored_quests(client, frame, scope)
        with patch.object(pickup.time, "monotonic", return_value=101.):
            await view.project_authored_quests(client, frame, scope)
            bridge.command.assert_awaited_once()
            changed = {**HANDOFF, "transform": {**DROP_POSE, "position": [1, 2, 3]}}
            latest = {**frame, "items": {HANDOFF_SOURCE: changed}}
            client.gameplay[native_loose_pickup.QUEST_FRAME] = latest
            await view.project_authored_quests(client, latest, scope)
            self.assertEqual(view._quest_placements[HANDOFF_SOURCE][0], changed)
            self.assertEqual(bridge.command.await_count, 2)

    async def test_streamed_quest_rechecks_the_same_placement_after_local_qualification_changes(self):
        scope = SESSION, EPOCH, SMUGGLER, HANDOFF_PAWN
        frame = {"map": SMUGGLER, "epoch": EPOCH, "items": {HANDOFF_STREAM: HANDOFF}}
        for reason in ("native_quest_placement_identity_unqualified", "native_quest_placement_capacity_unavailable"):
            with self.subTest(reason=reason):
                bridge = SimpleNamespace(command=AsyncMock(side_effect=[
                    pickup.PickupRefused(reason), {"status": "placed"},
                ]))
                client = SimpleNamespace(bridge=bridge, stock_interaction_scope=lambda: scope,
                                         last_game={"save_scope": SAVE}, gameplay_seen=100.,
                                         gameplay={native_loose_pickup.QUEST_FRAME: frame})
                view = pickup.GuestView()
                with patch.object(pickup.time, "monotonic", return_value=100.):
                    await view.project_authored_quests(client, frame, scope)
                with patch.object(pickup.time, "monotonic", return_value=101.):
                    await view.project_authored_quests(client, frame, scope)
                bridge.command.assert_awaited_once()
                client.gameplay_seen = 103.
                with patch.object(pickup.time, "monotonic", return_value=103.):
                    await view.project_authored_quests(client, frame, scope)
                self.assertEqual(bridge.command.await_count, 2)
                self.assertEqual(bridge.command.await_args_list[0], bridge.command.await_args_list[1])
                self.assertEqual(view._quest_placements[HANDOFF_STREAM][0], HANDOFF)

    async def test_quest_refusal_from_a_replaced_guest_save_does_not_affect_the_new_save(self):
        scope = SESSION, EPOCH, SMUGGLER, HANDOFF_PAWN
        frame = {"map": SMUGGLER, "epoch": EPOCH, "items": {HANDOFF_STREAM: HANDOFF}}
        view = pickup.GuestView()

        async def reject(*args, **options):
            client.last_game["save_scope"] = NEXT_EPOCH
            self.assertTrue(view._observe(client, scope))
            raise pickup.PickupRefused("native_quest_placement_retired")

        bridge = SimpleNamespace(command=AsyncMock(side_effect=reject))
        client = SimpleNamespace(bridge=bridge, stock_interaction_scope=lambda: scope,
                                 last_game={"save_scope": SAVE}, gameplay_seen=100.,
                                 gameplay={native_loose_pickup.QUEST_FRAME: frame})
        with patch.object(pickup.time, "monotonic", return_value=100.):
            await view.project_authored_quests(client, frame, scope)
            bridge.command.side_effect = None
            bridge.command.return_value = {"status": "placed"}
            await view.project_authored_quests(client, frame, scope)
        self.assertEqual(view._quest_placements[HANDOFF_STREAM][0], HANDOFF)
        self.assertEqual([attempt.args[3] for attempt in bridge.command.await_args_list], [SAVE, NEXT_EPOCH])

    async def test_quest_batch_rechecks_the_latest_desired_row_before_each_place(self):
        scope = SESSION, EPOCH, SMUGGLER, HANDOFF_PAWN
        other = HANDOFF_SOURCE.replace("_C_1", "_C_2")
        extra = HANDOFF_SOURCE.replace("_C_1", "_C_3")
        key = native_loose_pickup.QUEST_FRAME
        frame = {"map": SMUGGLER, "epoch": EPOCH, "items": {HANDOFF_SOURCE: HANDOFF, other: HANDOFF}}
        changed = {**HANDOFF, "transform": {**DROP_POSE, "position": [1, 2, 3]}}
        for label, latest, result in (
            ("removed", {**frame, "items": {}}, [HANDOFF_SOURCE]),
            ("relocated", {**frame, "items": {other: changed}}, [HANDOFF_SOURCE]),
            ("unavailable", None, [HANDOFF_SOURCE]),
            ("different visit", {**frame, "epoch": NEXT_EPOCH}, [HANDOFF_SOURCE]),
            ("different save", frame, [HANDOFF_SOURCE]),
            ("equivalent row and unrelated change",
             {**frame, "items": {other: {**HANDOFF, "transform": dict(DROP_POSE)}, extra: HANDOFF}},
             [HANDOFF_SOURCE, other]),
        ):
            with self.subTest(label=label):
                async def apply(*args, **options):
                    if args[6] == HANDOFF_SOURCE:
                        client.gameplay = {key: latest}
                        client.gameplay_seen = time.monotonic()
                        if label == "different save":
                            client.last_game["save_scope"] = NEXT_EPOCH
                    return {"status": "placed"}

                bridge = SimpleNamespace(command=AsyncMock(side_effect=apply))
                client = SimpleNamespace(bridge=bridge, stock_interaction_scope=lambda: scope,
                                         last_game={"save_scope": SAVE}, gameplay_seen=time.monotonic(),
                                         gameplay={key: frame})
                view = pickup.GuestView()
                def borrowed_frame():
                    return client.gameplay.get(key)

                await view.project_authored_quests(client, frame, scope, read_frame=borrowed_frame)
                self.assertEqual([call.args[6] for call in bridge.command.await_args_list], result)
                if label == "relocated":
                    self.assertNotIn(other, view._quest_attempts)
                    await view.project_authored_quests(client, latest, scope, read_frame=borrowed_frame)
                    self.assertEqual(bridge.command.await_args.args[6], other)
                    self.assertTrue(bridge.command.await_args.args[10].startswith("1.000000,2.000000,3.000000,"))

    async def test_quest_batch_clears_removals_but_skips_a_reappearing_source(self):
        scope = SESSION, EPOCH, SMUGGLER, HANDOFF_PAWN
        other = HANDOFF_SOURCE.replace("_C_1", "_C_2")
        key = native_loose_pickup.QUEST_FRAME
        frame = {"map": SMUGGLER, "epoch": EPOCH, "items": {HANDOFF_SOURCE: HANDOFF, other: HANDOFF}}

        async def apply(*args, **options):
            if args[8] == "clear-quest":
                client.gameplay = {key: {**frame, "items": {other: HANDOFF}}}
                return {"status": "cleared"}
            return {"status": "placed"}

        bridge = SimpleNamespace(command=AsyncMock(side_effect=apply))
        client = SimpleNamespace(bridge=bridge, stock_interaction_scope=lambda: scope,
                                 last_game={"save_scope": SAVE}, gameplay_seen=100., gameplay={key: frame})
        view = pickup.GuestView()
        with patch.object(pickup.time, "monotonic", return_value=100.):
            await view.project_authored_quests(client, frame, scope)
        with patch.object(pickup.time, "monotonic", return_value=100.5):
            empty = {**frame, "items": {}}
            client.gameplay[key] = empty
            await view.project_authored_quests(client, empty, scope)
        self.assertEqual([(call.args[6], call.args[8]) for call in bridge.command.await_args_list],
                         [(HANDOFF_SOURCE, "place-quest"), (other, "place-quest"), (HANDOFF_SOURCE, "clear-quest")])
        self.assertEqual(view._quest_placements, {other: (HANDOFF, 100., None)})

    async def test_stale_publication_cannot_restore_confirmed_sources(self):
        scope = SESSION, EPOCH, OBSERVATORY, pawn(1)
        prior = "3"
        frame = {"session": SESSION, "epoch": EPOCH, "map": OBSERVATORY, "items": {OTHER: CLASS}}
        bridge = SimpleNamespace(command=AsyncMock(side_effect=[{"status": "retired"}, {"status": "merged"},
                                                                  {"status": "restored"}]))
        client = SimpleNamespace(bridge=bridge, stock_interaction_scope=lambda: scope, last_game={"save_scope": SAVE},
                                 invite={"character_id": OWNER}, gameplay={pickup.FRAME: frame})
        view = pickup.GuestView()
        await view.project(client, frame)
        claim = {"actor": SOURCE, "class_path": CLASS, "map": OBSERVATORY, "epoch": EPOCH, "owner": OWNER}
        self.assertEqual(await view.present_claim(client, scope, claim, inventory=(GUID, CLASS, TEXT, prior)),
                         {"pickup_inventory_result": "merged"})
        await view.project(client, {**frame, "items": {}})
        self.assertFalse(await view.restore(client, scope, SOURCE, CLASS))
        self.assertFalse(await view.restore(client, scope, OTHER, CLASS))
        scope = SESSION, NEXT_EPOCH, OBSERVATORY, pawn(3)
        self.assertTrue(await view.restore(client, scope, SOURCE, CLASS))
        self.assertEqual([entry.args for entry in bridge.command.await_args_list], [
            (pickup.VIEW, SESSION, EPOCH, SAVE, OBSERVATORY, pawn(1), OTHER, CLASS, "retire"),
            (pickup.VIEW, SESSION, EPOCH, SAVE, OBSERVATORY, pawn(1), SOURCE, CLASS, "apply", GUID, TEXT, prior),
            (pickup.VIEW, SESSION, NEXT_EPOCH, SAVE, OBSERVATORY, pawn(3), SOURCE, CLASS, "restore"),
        ])

    async def test_inflight_pickup_uses_the_acknowledged_state_before_projection(self):
        scope = SESSION, EPOCH, OBSERVATORY, pawn(1)
        target = pickup.target(EPOCH, STREAM_SOURCE, CLASS)
        frame = {"session": SESSION, "epoch": EPOCH, "map": OBSERVATORY, "items": {STREAM_SOURCE: CLASS}}

        for replenished in (False, True):
            with self.subTest(replenished=replenished):
                host = gameplay_snapshot.HostSnapshots()
                client = service.Client.__new__(service.Client)
                client.gameplay_snapshots = gameplay_snapshot.ClientSnapshots()
                client.last_game = {"save_scope": SAVE}
                client.stock_interaction_scope = lambda: scope
                client._same_stock_input_visit = lambda asked_scope, save: (asked_scope, save) == (scope, SAVE)
                client.invite = {"character_id": OWNER}
                client.stock_pickup_slots = asyncio.Semaphore(1)
                client.control = Mock()
                client.resident_placed_pickup_view = view = pickup.GuestView()
                statuses = ({"status": "retired"}, {"status": "added"}, {"status": "replenished"}) if replenished else (
                    {"status": "restored"},)
                client.bridge = SimpleNamespace(command=AsyncMock(side_effect=statuses))

                def receive(placed):
                    reply = host.encode("guest", OWNER, client.gameplay_snapshots.base or "", {
                        "zone_epoch": EPOCH, "zone": OBSERVATORY, "viewer_role": "guest", "travel_in_progress": False,
                        "gameplay": {pickup.FRAME: placed},
                    }, field_updates=gameplay_snapshot.PLACED_PICKUP_LEVEL)
                    reply = link._decode_response(link._encode_response(reply, snapshot=True))["result"]
                    client.gameplay = client.gameplay_snapshots.read(reply, projection_only=(pickup.FRAME,))
                    self.assertNotIn(pickup.FRAME, client.gameplay)

                async def outcome(*args, **options):
                    if replenished:
                        receive({**frame, "items": {}, "replenished": {STREAM_SOURCE: CLASS}})
                        return {
                            native_loose_pickup.PROOF: {"actor": STREAM_SOURCE, "class_path": CLASS,
                                                       "map": OBSERVATORY, "epoch": EPOCH, "owner": OWNER},
                            native_inventory_grant.PICKUP: {},
                        }
                    receive(frame)
                    raise ValueError("The original pickup receipt is unavailable")

                async def present(owner, visit, operation, claim, inventory, apply):
                    self.assertEqual(await apply(inventory=(GUID, CLASS, TEXT, "-")),
                                     {"pickup_inventory_result": "added"})
                    return None, True

                client.guest_ui = SimpleNamespace(present_pickup=present)
                client.request_resident_stock_outcome = outcome
                if replenished:
                    receive(frame)
                    await view.project(client, client.gameplay_snapshots.read_only_section(pickup.FRAME))

                await client.finish_resident_placed_pickup(scope, SAVE, OPERATION, target)
                if replenished:
                    await view.project(client, client.gameplay_snapshots.read_only_section(pickup.FRAME))
                    self.assertNotIn(STREAM_SOURCE, view.hidden)
                    self.assertEqual([entry.args[8] for entry in client.bridge.command.await_args_list],
                                     ["retire", "apply-inventory", "replenish"])
                else:
                    client.bridge.command.assert_not_awaited()
                    self.assertEqual(view.confirmed, {STREAM_SOURCE: CLASS})

    async def test_replenish_reply_preserves_a_new_retirement_observed_during_projection(self):
        scope = SESSION, EPOCH, OBSERVATORY, pawn(1)
        retired = {"session": SESSION, "epoch": EPOCH, "map": OBSERVATORY, "items": {STREAM_SOURCE: CLASS}}
        replenished = {**retired, "items": {}, "replenished": {STREAM_SOURCE: CLASS}}
        view = pickup.GuestView()
        client = SimpleNamespace(stock_interaction_scope=lambda: scope, last_game={"save_scope": SAVE})

        async def command(*args, **options):
            if args[8] == "replenish":
                view.observe_publication(client, scope, dict(retired))
                return {"status": "replenished"}
            return {"status": "retired"}

        client.bridge = SimpleNamespace(command=AsyncMock(side_effect=command))
        await view.project(client, retired)
        await view.project(client, replenished)
        await view.project(client, view._frame)

        self.assertEqual(view.hidden, {STREAM_SOURCE: CLASS})
        self.assertEqual([entry.args[8] for entry in client.bridge.command.await_args_list],
                         ["retire", "replenish", "retire"])

    async def test_pickup_projection_reuses_acknowledged_rows_across_unrelated_snapshots(self):
        scope = SESSION, EPOCH, OBSERVATORY, pawn(1)
        item_frame = {"session": SESSION, "epoch": EPOCH, "map": OBSERVATORY, "items": {SOURCE: CLASS}}
        host, snapshots = gameplay_snapshot.HostSnapshots(), gameplay_snapshot.ClientSnapshots()
        bridge = SimpleNamespace(command=AsyncMock(return_value={"status": "retired"}))
        client = SimpleNamespace(bridge=bridge, stock_interaction_scope=lambda: scope, last_game={"save_scope": SAVE})
        view = pickup.GuestView()

        def receive(sequence):
            reply = host.encode("guest", OWNER, snapshots.base or "", {
                "zone_epoch": EPOCH, "zone": OBSERVATORY, "viewer_role": "guest", "travel_in_progress": False,
                "gameplay": {pickup.FRAME: item_frame, "players": {"sequence": sequence}},
            }, field_updates=gameplay_snapshot.PLACED_PICKUP_LEVEL if snapshots.base else False)
            decoded = link._decode_response(link._encode_response(reply, snapshot=True))["result"]
            return snapshots.read(decoded, projection_only=(pickup.FRAME,))

        displayed = receive(1)
        first = snapshots.read_only_section(pickup.FRAME)
        self.assertEqual(first["items"], {SOURCE: CLASS})
        self.assertNotIn(pickup.FRAME, displayed)
        with patch.object(pickup, "source_map", wraps=pickup.source_map) as validate:
            await view.project(client, first)
            first_count = validate.call_count
            self.assertGreater(first_count, 0)
            displayed["players"]["sequence"] = -1
            for sequence in range(2, 10):
                displayed = receive(sequence)
                self.assertIs(snapshots.read_only_section(pickup.FRAME), first)
                self.assertNotIn(pickup.FRAME, displayed)
                self.assertEqual(displayed["players"]["sequence"], sequence)
                await view.project(client, snapshots.read_only_section(pickup.FRAME))
            self.assertEqual(validate.call_count, first_count)
            self.assertEqual(bridge.command.await_count, 1)

            item_frame["items"][OTHER] = CLASS
            receive(10)
            second = snapshots.read_only_section(pickup.FRAME)
            self.assertIsNot(second, first)
            await view.project(client, second)
            self.assertEqual(bridge.command.await_count, 2)
            self.assertEqual(view.hidden, {SOURCE: CLASS, OTHER: CLASS})

            # A changed pawn or save must reapply even the same publication.
            client.last_game["save_scope"] = NEXT_EPOCH
            await view.project(client, second)
            self.assertEqual(bridge.command.await_count, 4)

            snapshots.clear()
            self.assertIsNone(snapshots.read_only_section(pickup.FRAME))

    async def test_unavailable_source_is_retried_without_blocking_other_confirmed_items(self):
        scope = SESSION, EPOCH, OBSERVATORY, pawn(1)
        frame = {"session": SESSION, "epoch": EPOCH, "map": OBSERVATORY, "items": {SOURCE: CLASS, OTHER: CLASS}}
        bridge = SimpleNamespace(command=AsyncMock(side_effect=[
            pickup.PickupRefused("native_placed_pickup_source_unavailable"), {"status": "retired"}, {"status": "retired"},
        ]))
        client = SimpleNamespace(bridge=bridge, stock_interaction_scope=lambda: scope, last_game={"save_scope": SAVE})
        view = pickup.GuestView()
        await view.project(client, frame)
        self.assertEqual(view.hidden, {OTHER: CLASS})
        await view.project(client, frame)
        self.assertEqual(bridge.command.await_count, 2)
        view.retry_at[SOURCE] = 0
        await view.project(client, frame)
        self.assertEqual(view.hidden, {SOURCE: CLASS, OTHER: CLASS})
        self.assertEqual([call.args[6] for call in bridge.command.await_args_list], [SOURCE, OTHER, SOURCE])
