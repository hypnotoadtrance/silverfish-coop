import unittest
from types import SimpleNamespace
from unittest.mock import AsyncMock, Mock, patch

from tools.silverfish import native_inventory_grant, party
from tools.silverfish.travel import OBSERVATORY


CHARACTER, GUID = "guest-character", "A" * 32
EPOCH, OPERATION = "b" * 32, "c" * 32
CLASS = "/Game/Classes/Weapons/Wep_Pistol.Wep_Pistol_C"
PAWN = "exact enrolled pawn"


class NativeInventoryGrantTests(unittest.IsolatedAsyncioTestCase):
    def test_resident_predecessor_is_scoped_to_recipient_pawn_and_process(self):
        first = SimpleNamespace(character_id=CHARACTER, runtime_id="one")
        second = SimpleNamespace(character_id="second", runtime_id="two")
        host = SimpleNamespace(zone_epoch=EPOCH, members=SimpleNamespace(members=[first, second]))
        typed = {native_inventory_grant.PICKUP: {"guid": GUID, "text": "(Ammo=7)"}}

        def grant(member, pawn):
            return native_inventory_grant.with_pickup_row(
                host, typed, {}, member.character_id, OBSERVATORY, GUID,
                resident_pawn=pawn)[native_inventory_grant.PICKUP]

        original = grant(first, "P1")
        other = grant(second, "P2")
        self.assertNotIn("previous_item", other)
        self.assertNotIn("previous_item", grant(second, None))
        self.assertEqual(grant(second, "P2")["previous_item"], other["revision"])
        second.runtime_id = "replacement"
        self.assertNotIn("previous_item", grant(second, "P2"))
        self.assertEqual(grant(first, "P1")["previous_item"], original["revision"])
        self.assertNotIn("previous_item", grant(first, "rebound"))
        self.assertNotIn("previous_item", typed[native_inventory_grant.PICKUP])

    def test_committed_pickup_advances_only_the_recipient_even_without_a_typed_row(self):
        host = SimpleNamespace(zone_epoch=EPOCH, guest_pickup_revisions={})
        outcome = {"claimed": GUID}
        typed = {native_inventory_grant.PICKUP: {"guid": GUID, "text": "(Ammo=7)"}}
        self.assertIs(native_inventory_grant.with_pickup_row(host, {}, outcome, CHARACTER, OBSERVATORY, GUID),
                      outcome)
        self.assertEqual(host.guest_pickup_revisions, {CHARACTER: 1})
        native_inventory_grant.next_view_revision(host)
        receipt = native_inventory_grant.with_pickup_row(host, typed, outcome, CHARACTER, OBSERVATORY, GUID)
        self.assertEqual(receipt[native_inventory_grant.PICKUP]["previous_pickup"], 1)
        self.assertEqual(receipt[native_inventory_grant.PICKUP]["revision"], 3)
        self.assertEqual(host.guest_pickup_revisions, {CHARACTER: 3})
        self.assertNotIn(native_inventory_grant.PICKUP, outcome)
        self.assertIs(native_inventory_grant.with_pickup_row(host, typed, outcome, "host", OBSERVATORY, GUID),
                      outcome)
        self.assertEqual(host.guest_pickup_revisions, {CHARACTER: 3})

    async def test_host_settles_grant_once_and_rejects_conflicting_replay(self):
        frame = {"map": OBSERVATORY, "state": "hosting", "ack": {"message": "added"}}
        host = SimpleNamespace(
            party=party.new_party(), control=Mock(), guest_inventory_grants={},
            zone_epoch=EPOCH, last_game=frame.copy(), native_guest=True, native_profile=True,
            native_recipients=lambda: {CHARACTER: {"pawn": PAWN, "connected": True}},
            stopping=False, transitioning=False, native_checkpoint_unsafe=False, checkpoint_native=AsyncMock(),
        )
        bridge = SimpleNamespace(local_bridge=object(), command=AsyncMock(return_value=frame))
        target = f"{EPOCH}@{GUID}@{CLASS}@(Ammo=7)"
        with patch("tools.silverfish.native_inventory.retain_guest_save", AsyncMock(return_value=True)):
            first = await native_inventory_grant.accept(host, bridge, CHARACTER, target, OPERATION)
            self.assertEqual(first, await native_inventory_grant.accept(host, bridge, CHARACTER, target, "d" * 32))
            with self.assertRaisesRegex(party.RuleError, "refused_guid"):
                await native_inventory_grant.accept(host, bridge, CHARACTER, target.replace("Ammo=7", "Ammo=8"), "e" * 32)
            host.zone_epoch = "f" * 32
            with self.assertRaisesRegex(party.RuleError, "scope_changed"):
                await native_inventory_grant.accept(host, bridge, CHARACTER, target, OPERATION)
        bridge.command.assert_awaited_once_with(native_inventory_grant.APPLY, PAWN, GUID, CLASS, "(Ammo=7)", timeout=3)
        host.checkpoint_native.assert_not_awaited()

    async def test_item_from_a_mounted_mod_can_be_granted(self):
        frame = {"map": OBSERVATORY, "state": "hosting", "ack": {"message": "added"}}
        host = SimpleNamespace(
            party=party.new_party(), control=Mock(), guest_inventory_grants={},
            zone_epoch=EPOCH, last_game=frame.copy(), native_guest=True, native_profile=True,
            native_recipients=lambda: {CHARACTER: {"pawn": PAWN, "connected": True}},
            stopping=False, transitioning=False, native_checkpoint_unsafe=False, checkpoint_native=AsyncMock(),
        )
        bridge = SimpleNamespace(local_bridge=object(), command=AsyncMock(return_value=frame))
        item = "/CommunityItems/Food/BeanSoup.BeanSoup_C"
        target = f"{EPOCH}@{GUID}@{item}@(Ammo=1)"
        with patch("tools.silverfish.native_inventory.retain_guest_save", AsyncMock(return_value=True)):
            await native_inventory_grant.accept(host, bridge, CHARACTER, target, OPERATION)
            for path in ("/BeanSoup.BeanSoup_C", "/CommunityItems//BeanSoup.BeanSoup_C",
                         "/CommunityItems/Food/../BeanSoup.BeanSoup_C", "/CommunityItems/BeanSoup.Other_C"):
                with self.subTest(path=path), self.assertRaisesRegex(party.RuleError, "invalid_native_inventory_grant"):
                    await native_inventory_grant.accept(host, bridge, CHARACTER, target.replace(item, path), OPERATION)
        bridge.command.assert_awaited_once_with(native_inventory_grant.APPLY, PAWN, GUID, item, "(Ammo=1)", timeout=3)
        host.checkpoint_native.assert_not_awaited()

    async def test_stack_grants_on_same_guid_settle_by_operation(self):
        frame = {"map": OBSERVATORY, "state": "hosting", "ack": {"message": "increased"}}
        host = SimpleNamespace(
            party=party.new_party(), control=Mock(), guest_inventory_grants={},
            zone_epoch=EPOCH, last_game=frame.copy(), native_guest=True, native_profile=True,
            native_recipients=lambda: {CHARACTER: {"pawn": PAWN, "connected": True}},
            stopping=False, transitioning=False, native_checkpoint_unsafe=False, checkpoint_native=AsyncMock(),
        )
        bridge = SimpleNamespace(local_bridge=object(), command=AsyncMock(return_value=frame))
        stack = f"{EPOCH}@{GUID}@{CLASS}@stack:"
        next_operation = "e" * 32
        with patch("tools.silverfish.native_inventory.retain_guest_save", AsyncMock(return_value=True)):
            first = await native_inventory_grant.accept(host, bridge, CHARACTER, stack + "4", OPERATION)
            second = await native_inventory_grant.accept(host, bridge, CHARACTER, stack + "2", next_operation)
            self.assertEqual(first[native_inventory_grant.RESULT]["units"], 4)
            self.assertEqual(second[native_inventory_grant.RESULT]["units"], 2)
            self.assertEqual(first, await native_inventory_grant.accept(host, bridge, CHARACTER, stack + "4", OPERATION))
            with self.assertRaisesRegex(party.RuleError, "refused_guid"):
                await native_inventory_grant.accept(host, bridge, CHARACTER, stack + "2", OPERATION)
            with self.assertRaisesRegex(party.RuleError, "invalid_native_inventory_grant"):
                await native_inventory_grant.accept(host, bridge, CHARACTER, stack + "2147483648", "f" * 32)
        self.assertEqual([call.args for call in bridge.command.await_args_list], [
            (native_inventory_grant.APPLY, PAWN, GUID, CLASS, "stack:4", OPERATION),
            (native_inventory_grant.APPLY, PAWN, GUID, CLASS, "stack:2", next_operation),
        ])
        host.checkpoint_native.assert_not_awaited()
