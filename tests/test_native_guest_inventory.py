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
        client = SimpleNamespace(
            last_game={"native_resident_guest_status": True, "state": "connected", "map": AREA,
                       "save_scope": uuid.UUID(OWNER).hex, "pawns": {"local": {"name": PAWN}}},
            host_session=SESSION, zone_epoch=EPOCH, expected_zone=AREA, invite={"character_id": OWNER},
            transport=SimpleNamespace(game_access=True, request=AsyncMock(side_effect=request)),
            bridge=SimpleNamespace(project_guest_inventory=AsyncMock(side_effect=project)), control=Mock(),
            needs_travel=False, server_transitioning=False, stopping=False,
        )
        client.bridge.snapshot = lambda: client.last_game
        return client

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

    async def test_same_pawn_name_rehydrates_when_a_newer_native_frame_loses_its_save(self):
        client, boot = self.client(self.request), inventory.GuestBootstrap()
        client.last_game["sequence"] = 10
        # A compact command reply can overtake the worker's cached status.
        client.bridge.snapshot = lambda: {**client.last_game, "sequence": 12}
        await boot.sync(client)
        await boot.running[1]
        await boot.sync(client)
        client.last_game["sequence"] = 12
        self.assertTrue(boot.ready(client))
        client.last_game.update({"sequence": 13, inventory.HYDRATED_SAVE: True})
        self.assertTrue(boot.ready(client))

        client.last_game.pop(inventory.HYDRATED_SAVE)
        client.last_game["sequence"] = 14
        self.assertFalse(boot.ready(client))
        client.last_game["native_guest_binding_pending"] = PAWN
        self.assertFalse(boot.ready(client))
        await boot.sync(client)
        self.assertIsNone(boot.running)
        self.host_bridge.capture_guest_inventory.assert_awaited_once()

        del client.last_game["native_guest_binding_pending"]
        client.last_game["sequence"] = 15
        self.assertFalse(boot.ready(client))
        gear = BODY_WITH_STASH.replace(b"item\tbackpack\t0", b"item\tequipment\t1")
        self.host_bridge.capture_guest_inventory.return_value = gear
        client.bridge.snapshot = lambda: client.last_game
        await boot.sync(client)
        await boot.running[1]
        await boot.sync(client)
        client.bridge.project_guest_inventory.assert_awaited_with(
            SESSION, EPOCH, AREA, uuid.UUID(OWNER).hex, PAWN, 2, gear)
        self.assertTrue(boot.ready(client))
        client.last_game.update({"sequence": 16, inventory.HYDRATED_SAVE: True})
        await boot.sync(client)
        self.assertIsNone(boot.running)
        self.assertEqual(self.host_bridge.capture_guest_inventory.await_count, 2)
        await boot.close()

    async def test_interrupted_snapshot_resumes_at_the_missing_chunk(self):
        requested = []

        async def interrupt(payload, *, timeout):
            operation, index = payload["operation_id"], int(payload["target"].rsplit("@", 1)[1])
            requested.append((operation, index))
            if len(requested) == 3:
                raise TimeoutError("third chunk reply was lost")
            return await self.request(payload, timeout=timeout)

        client, boot = self.client(interrupt), inventory.GuestBootstrap()
        with patch.object(inventory, "CHUNK_BYTES", 256), patch.object(inventory, "_RETRY_INTERVAL", 0):
            await boot.sync(client)
            await boot.running[1]
            self.assertFalse(boot.ready(client))
            client.bridge.project_guest_inventory.assert_not_awaited()

            client.transport.game_access = False
            await boot.sync(client)
            client.transport.game_access = True
            await boot.sync(client)
            await boot.running[1]

        self.assertTrue(boot.ready(client))
        operation = requested[0][0]
        expected_indices = [0, 1, 2, *range(2, len(requested) - 1)]
        self.assertEqual(requested, [(operation, index) for index in expected_indices])
        self.host_bridge.capture_guest_inventory.assert_awaited_once()
        client.bridge.project_guest_inventory.assert_awaited_once_with(
            SESSION, EPOCH, AREA, uuid.UUID(OWNER).hex, PAWN, 1, BODY)
        await boot.close()

    async def test_expired_partial_snapshot_restarts_with_a_new_capture(self):
        requested = []

        async def expire(payload, *, timeout):
            operation, index = payload["operation_id"], int(payload["target"].rsplit("@", 1)[1])
            requested.append((operation, index))
            if len(requested) == 2:
                self.source.transfers[OWNER].expires = 0
            try:
                return await self.request(payload, timeout=timeout)
            except RuntimeError as error:
                return {"ok": False, "error": str(error)}

        client, boot = self.client(expire), inventory.GuestBootstrap()
        with patch.object(inventory, "CHUNK_BYTES", 256), patch.object(inventory, "_RETRY_INTERVAL", 0):
            await boot.sync(client)
            await boot.running[1]
            client.bridge.project_guest_inventory.assert_not_awaited()
            self.host_bridge.capture_guest_inventory.return_value = BODY_WITH_STASH

            await boot.sync(client)
            await boot.sync(client)
            await boot.running[1]

        first, second, third = requested[:3]
        self.assertEqual((first[1], second[1], third[1]), (0, 1, 0))
        self.assertEqual(first[0], second[0])
        self.assertNotEqual(first[0], third[0])
        self.assertTrue(boot.ready(client))
        self.assertEqual(self.host_bridge.capture_guest_inventory.await_count, 2)
        client.bridge.project_guest_inventory.assert_awaited_once_with(
            SESSION, EPOCH, AREA, uuid.UUID(OWNER).hex, PAWN, 2, BODY_WITH_STASH)
        await boot.close()

    async def test_lost_projection_reply_reuses_the_verified_snapshot(self):
        client, boot = self.client(self.request), inventory.GuestBootstrap()
        project = client.bridge.project_guest_inventory
        apply = project.side_effect

        async def lose_reply(*arguments):
            if project.await_count == 1:
                raise TimeoutError("projection reply was lost")
            return {**await apply(*arguments), "state": "already_applied"}

        project.side_effect = lose_reply
        with patch.object(inventory, "CHUNK_BYTES", 256), patch.object(inventory, "_RETRY_INTERVAL", 0):
            await boot.sync(client)
            await boot.running[1]
            self.assertFalse(boot.ready(client))
            requests = client.transport.request.await_count

            await boot.sync(client)
            await boot.sync(client)
            await boot.running[1]

        self.assertTrue(boot.ready(client))
        self.assertEqual(client.transport.request.await_count, requests)
        self.assertEqual(project.await_count, 2)
        self.assertEqual(project.await_args_list[0], project.await_args_list[1])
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
