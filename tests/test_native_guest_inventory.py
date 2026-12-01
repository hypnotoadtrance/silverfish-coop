from hashlib import sha256
from types import SimpleNamespace
import unittest
from unittest.mock import AsyncMock, Mock, patch
import uuid

from tools.silverfish import native_guest_inventory as inventory


AREA = "/Game/Classes/Maps/Maps_OverWorld/Observitory_P"
SESSION = "1" * 32
EPOCH = "2" * 32
OWNER = "aaaaaaaa-aaaa-4aaa-aaaa-aaaaaaaaaaaa"
PAWN = f"Player_FP_C {AREA}.Observitory_P:PersistentLevel.Player_FP_C_1"
BODY = b"inventory-layout\t1\t8\t-1\t1\nitem\tbackpack\t0\t" + (
    b";".join(sha256(str(value).encode()).hexdigest().encode() for value in range(30))
) + b"\n"
CHARACTER_TEXT = '(Character_Name="Sølv\tScout\n雪",VoxRef=Scout,Traits=(Bounty))'.encode("utf-8")
CHARACTER_ROW = b"character-profile\t1\t" + CHARACTER_TEXT.hex().upper().encode("ascii") + b"\n"
BODY_WITH_CHARACTER = BODY.replace(b"\n", b"\n" + CHARACTER_ROW, 1)
BODY_WITH_STASH = BODY_WITH_CHARACTER + (
    b"stash-layout\t1\t0\t1\nstash\t" + b"A" * 32 + b"\t1\nstash-item\t" + b"B" * 32 +
    b"\t/Game/Classes/Items/Item_Example.Item_Example_C\t(Ammo=2)\n"
)


class GuestInventoryBootstrapTests(unittest.IsolatedAsyncioTestCase):
    def setUp(self):
        self.source = inventory.HostSnapshots()
        self.host = SimpleNamespace(
            native_recipients=lambda: {OWNER: {"connected": True, "pawn": PAWN}},
            authenticated_guest=lambda key: ("guest", OWNER) if key == "admitted" else None,
            last_game={"state": "hosting", "map": AREA}, transitioning=False, stopping=False,
            native_checkpoint_unsafe=False, control=SimpleNamespace(generation=SESSION), zone_epoch=EPOCH,
        )
        self.host_bridge = SimpleNamespace(local_bridge=object(), capture_guest_inventory=AsyncMock(return_value=BODY))

    async def request(self, payload, *, timeout):
        result = await self.source.read(
            self.host, self.host_bridge, "admitted", OWNER, payload["operation_id"], payload["target"])
        return {"ok": True, **result}

    def client(self, request):
        async def project(session, epoch, area, scope, pawn, revision, body):
            return {"scope": scope, "session": session, "epoch": epoch, "map": area, "pawn": pawn,
                    "revision": revision, "state": "applied"}
        return SimpleNamespace(
            last_game={"native_resident_guest_status": True, "state": "connected", "map": AREA,
                       "save_scope": uuid.UUID(OWNER).hex, "pawns": {"local": {"name": PAWN}}},
            host_session=SESSION, zone_epoch=EPOCH, expected_zone=AREA, invite={"character_id": OWNER},
            transport=SimpleNamespace(game_access=True, request=AsyncMock(side_effect=request)),
            bridge=SimpleNamespace(project_guest_inventory=AsyncMock(side_effect=project)), control=Mock(),
            needs_travel=False, server_transitioning=False, stopping=False,
        )

    async def test_chunked_snapshot_is_captured_once_and_preserved_on_rejoin(self):
        client, boot = self.client(self.request), inventory.GuestBootstrap()
        self.host_bridge.capture_guest_inventory.return_value = BODY_WITH_STASH
        with patch.object(inventory, "CHUNK_BYTES", 256):
            self.assertFalse(boot.ready(client))
            await boot.sync(client)
            await boot.running[1]
        self.assertTrue(boot.ready(client))
        self.assertGreater(client.transport.request.await_count, 1)
        self.host_bridge.capture_guest_inventory.assert_awaited_once_with(SESSION, EPOCH, AREA, OWNER, PAWN)
        client.bridge.project_guest_inventory.assert_awaited_once_with(
            SESSION, EPOCH, AREA, uuid.UUID(OWNER).hex, PAWN, 1, BODY_WITH_STASH)

        client.last_game["pawns"]["local"]["name"] = PAWN + "3"
        client.last_game[inventory.HYDRATED_SAVE] = True
        await boot.sync(client)
        self.assertTrue(boot.ready(client))
        self.assertEqual(client.bridge.project_guest_inventory.await_count, 1)
        await boot.close()

    async def test_replaced_guest_save_fetches_equipment_again_in_the_same_host_session(self):
        client, boot = self.client(self.request), inventory.GuestBootstrap()
        await boot.sync(client)
        await boot.running[1]
        await boot.sync(client)
        new_pawn = PAWN + "3"
        client.last_game["pawns"]["local"]["name"] = new_pawn
        gear = BODY.replace(b"item\tbackpack\t0", b"item\tequipment\t1")
        self.host_bridge.capture_guest_inventory.return_value = gear
        self.host.native_recipients = lambda: {OWNER: {"connected": True, "pawn": new_pawn}}

        self.assertFalse(boot.ready(client))
        await boot.sync(client)
        await boot.running[1]
        client.bridge.project_guest_inventory.assert_awaited_with(
            SESSION, EPOCH, AREA, uuid.UUID(OWNER).hex, new_pawn, 2, gear)
        self.assertTrue(boot.ready(client))
        await boot.close()

    async def test_unknown_or_unbounded_character_record_is_refused_before_transfer(self):
        for row in (b"character-profile\t2\t2829\n", b"character-profile\t1\t282\n",
                    b"character-profile\t1\t" + b"A0" * 8193 + b"\n"):
            with self.subTest(length=len(row)):
                self.host_bridge.capture_guest_inventory.return_value = BODY.replace(b"\n", b"\n" + row, 1)
                with self.assertRaisesRegex(RuntimeError, "native_guest_inventory_capture_invalid"):
                    await self.request({"target": f"{SESSION}@{EPOCH}@0", "operation_id": "4" * 32}, timeout=5)
                self.assertFalse(self.source.transfers)

    async def test_stale_visit_and_bad_digest_do_not_reach_the_game(self):
        async def incorrect_reply(payload, *, timeout):
            reply = await self.request(payload, timeout=timeout)
            reply[inventory.RESULT]["digest"] = "0" * 64
            return reply

        client, boot = self.client(incorrect_reply), inventory.GuestBootstrap()
        await boot.sync(client)
        await boot.running[1]
        client.bridge.project_guest_inventory.assert_not_awaited()
        self.assertFalse(boot.ready(client))
        self.assertEqual(boot.last_error, "native_guest_inventory_body_mismatch")

        self.host.zone_epoch = "3" * 32
        with self.assertRaisesRegex(RuntimeError, "native_guest_inventory_host_view_unavailable"):
            await self.request({"target": f"{SESSION}@{EPOCH}@0", "operation_id": "4" * 32}, timeout=5)
        self.assertEqual(self.host_bridge.capture_guest_inventory.await_count, 1)
        await boot.close()
