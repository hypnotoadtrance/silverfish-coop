import time
from types import SimpleNamespace
import unittest
import uuid
from unittest.mock import AsyncMock, Mock, patch

from tools.silverfish import native_flare, native_inventory_layout
from tools.silverfish.local_bridge import LocalCommandReplyUnavailable
from tools.silverfish.travel import OBSERVATORY


class StockFlareReceiptTests(unittest.TestCase):
    def test_discovered_projectile_receipt_accepts_a_mounted_content_class(self):
        item = "/ModContent/Grenades/CustomFlash.CustomFlash_C"
        path = f"{OBSERVATORY}.Observitory_P:PersistentLevel.CustomProjectile_C_25"
        row = [native_flare.ACTION, OBSERVATORY, "guest", "A" * 32, "0", "2", "1", item, path, "12000"]
        proof = native_flare.parse(row, "hosting", OBSERVATORY)
        self.assertEqual((proof["class_path"], proof["projectile"], proof["fuse_ms"]), (item, path, 12000))
        row[8] = path.replace("PersistentLevel", "DifferentLevel")
        with self.assertRaises(ValueError):
            native_flare.parse(row, "hosting", OBSERVATORY)

    def test_each_stock_class_verifies_only_its_own_projectile(self):
        for item, projectile in native_flare.CLASSES.items():
            with self.subTest(item=item):
                path = f"{OBSERVATORY}.Observitory_P:PersistentLevel.{projectile}_25"
                row = [native_flare.ACTION, OBSERVATORY, "guest", "A" * 32, "0", "2", "1", item, path]
                if item == native_flare.PIPE_BOMB:
                    row.append("1250")
                proof = native_flare.parse(row, "hosting", OBSERVATORY)
                self.assertEqual((proof["before"], proof["after"], proof["projectile"]), (2, 1, path))
                row[8] = path.replace(projectile, "Unrecognized_Projectile_C")
                with self.assertRaises(ValueError):
                    native_flare.parse(row, "hosting", OBSERVATORY)

    def test_pipe_bomb_requires_its_stock_remaining_fuse(self):
        row = [native_flare.INPUT, OBSERVATORY, "guest", "77", "C" * 32, "0", native_flare.PIPE_BOMB]
        self.assertEqual(native_flare.parse([*row, "0"], "connected", OBSERVATORY)["fuse_ms"], 0)
        for extra in ([], ["-1"], ["0001"], ["60001"]):
            with self.subTest(extra=extra), self.assertRaises(ValueError):
                native_flare.parse(row + extra, "connected", OBSERVATORY)
        row[-1] = "/Game/Classes/Equipment/Eqp_Bolt.Eqp_Bolt_C"
        with self.assertRaises(ValueError):
            native_flare.parse([*row, "400"], "connected", OBSERVATORY)

    def test_bolt_uses_the_stack_throw_path_without_accepting_a_flare_receipt(self):
        bolt = "/Game/Classes/Equipment/Eqp_Bolt.Eqp_Bolt_C"
        row = [native_flare.INPUT, OBSERVATORY, "guest", "77", "C" * 32, "1", bolt]
        self.assertEqual(native_flare.parse(row, "connected", OBSERVATORY),
                         {"map": OBSERVATORY, "pawn": "guest", "sequence": 77,
                          "guid": "C" * 32, "toss": "1", "class_path": bolt})
        wrong_projectile = f"{OBSERVATORY}.Observitory_P:PersistentLevel.Flare_Projectile_BP_C_25"
        with self.assertRaisesRegex(ValueError, "Invalid stock flare throw receipt"):
            native_flare.parse([native_flare.ACTION, OBSERVATORY, "guest", "C" * 32, "1", "1", "0",
                                bolt, wrong_projectile], "hosting", OBSERVATORY)

    def test_receipt_requires_exactly_one_consumed_unit_and_current_map(self):
        item, projectile = next(iter(native_flare.CLASSES.items()))
        path = f"{OBSERVATORY}.Observitory_P:PersistentLevel.{projectile}_25"
        row = [native_flare.ACTION, OBSERVATORY, "guest", "B" * 32, "0", "2", "0", item, path]
        with self.assertRaises(ValueError):
            native_flare.parse(row, "hosting", OBSERVATORY)
        row[6] = "1"
        with self.assertRaises(ValueError):
            native_flare.parse(row, "hosting", "/Game/AnotherMap")


class ResidentThrowableReceiptTests(unittest.TestCase):
    def setUp(self):
        self.session, self.epoch, self.scope, self.operation, self.owner = (char * 32 for char in "12345")
        self.pawn = f"Player_FP_C {OBSERVATORY}.Observitory_P:PersistentLevel.Player_FP_C_3"
        self.guid = "A" * 32

    def request(self, item, fuse_ms):
        return "|".join((self.guid, item, "2", "0", str(fuse_ms), "100.000,-30.125,50.000", "-40.000,175.125,0.000"))

    def test_typed_local_result_carries_current_seat_and_stock_fuse(self):
        item = native_flare.PIPE_BOMB
        body = self.request(item, 150)
        line = "\t".join((native_flare.RESIDENT, self.session, self.epoch, self.scope, OBSERVATORY,
                          self.pawn, "14", body)).encode("ascii")
        parsed = native_flare.parse_resident_input(line)
        self.assertIsInstance(parsed, native_flare.ThrowableInput)
        self.assertEqual((parsed.sequence, parsed.body), (14, body))
        self.assertEqual(parsed.target, f"{self.session}@{self.epoch}@14@{body}")
        self.assertIsNone(native_flare.parse_resident_input(line.replace(b"|150", b"|60001")))
        self.assertIsNone(native_flare.parse_resident_input(line.replace(b"|150", b"|-1")))
        location, rotation = body.rsplit("|", 2)[1:]
        for invalid in (b"nan,-30.125,50.000", b"10000000.001,-30.125,50.000", b"-",
                        b"100.000,50.000", b"1e2,-30.125,50.000"):
            with self.subTest(location=invalid):
                self.assertIsNone(native_flare.parse_resident_input(line.replace(location.encode(), invalid)))
        self.assertIsNone(native_flare.parse_resident_input(line.replace(rotation.encode(), b"-361.000,0.000,0.000")))
        self.assertIsInstance(native_flare.parse_resident_input(
            line.replace(f"{location}|{rotation}".encode(), b"-|-")), native_flare.ThrowableInput)

    def test_exact_debit_and_known_projectile_are_verified_on_both_replies(self):
        for item, projectile_class in native_flare.CLASSES.items():
            with self.subTest(item=item):
                fuse = 1100 if item == native_flare.PIPE_BOMB else -1
                body = self.request(item, fuse)
                op = f"op:{self.operation}"
                fields = ("ticket", native_flare.RESIDENT, self.scope, OBSERVATORY, self.owner, self.pawn,
                          "14", body, op)
                header = "\t".join((native_flare.RESIDENT + "-reply", "1", "ticket", OBSERVATORY, self.pawn,
                                    self.owner, "14", op, "accepted")) + "\n"
                projectile = f"{OBSERVATORY}.Observitory_P:PersistentLevel.{projectile_class}_44"
                row = "\t".join(("throw", self.guid, "2", "1", item, projectile, str(fuse), "0")) + "\n"
                proof = native_flare.parse_resident_reply(header + row, fields)
                self.assertEqual((proof["before"], proof["after"], proof["projectile"]), (2, 1, projectile))
                for forged in (row.replace("\t2\t1\t", "\t2\t0\t"),
                               row.replace(self.guid, "B" * 32),
                               row.replace(projectile_class, "WrongProjectile_C")):
                    with self.assertRaises((RuntimeError, ValueError)):
                        native_flare.parse_resident_reply(header + forged, fields)


class StockFlareRetryTests(unittest.IsolatedAsyncioTestCase):
    async def test_throw_keeps_its_operation_through_a_temporary_owner_gap(self):
        session, epoch, scope, owner = (char * 32 for char in "1234")
        pawn = f"Player_FP_C {OBSERVATORY}.Observitory_P:PersistentLevel.Player_FP_C_3"
        item, projectile_class = next(iter(native_flare.CLASSES.items()))
        guid = "A" * 32
        request = native_flare.ThrowableInput((session, epoch, scope, OBSERVATORY, pawn), 14, f"{guid}|{item}|2|0|-1|10.000,20.000,30.000|0.000,90.000,0.000")
        projectile = f"{OBSERVATORY}.Observitory_P:PersistentLevel.{projectile_class}_44"
        evidence = {"status": "accepted", "map": OBSERVATORY, "pawn": pawn, "guid": guid,
                    "before": 2, "after": 1, "class_path": item, "projectile": projectile, "toss": "0"}
        visit = SimpleNamespace(area=OBSERVATORY, pawn=pawn)
        for gate in ("worker owner", "native scope", "after settlement", "downed"):
            with self.subTest(gate=gate):
                host = SimpleNamespace(
                    resident_native_host=True, last_game={"save_scope": scope},
                    party={"players": {owner: {"downed": gate == "downed"}}, "pending_spawns": set()},
                    queue_guest_save=Mock(),
                )
                bridge = SimpleNamespace(local_bridge=object(), input_namespace=uuid.NAMESPACE_OID, command=AsyncMock())
                bridge.command.side_effect = ([{"status": "native_guest_flare_refused_scope"}, evidence]
                                              if gate == "native scope" else [evidence, evidence])

                async def submit(action, operation, target):
                    self.assertEqual(action, native_flare.RESIDENT)
                    return await native_flare.perform_resident(host, bridge, "guest", owner, operation, target)

                client = SimpleNamespace(
                    stock_interaction_scope=lambda: (session, epoch, OBSERVATORY, pawn),
                    last_game={"native_resident_guest_status": True, "save_scope": scope},
                    bridge=bridge, invite={"character_id": owner}, gameplay_action=AsyncMock(side_effect=submit),
                    control=Mock(),
                )
                lookups = {"worker owner": [None, visit, visit], "native scope": [visit, visit, visit],
                           "after settlement": [visit, None, visit, visit], "downed": [visit]}[gate]
                actions = native_inventory_layout.GuestPersonalActions()
                with patch.object(native_flare.native_guest_inventory.HostSnapshots, "visit", side_effect=lookups):
                    retry = await actions._send(client, request)
                    if gate == "downed":
                        self.assertFalse(retry)
                        bridge.command.assert_not_awaited()
                        continue
                    self.assertTrue(retry)
                    self.assertFalse(await actions._send(client, request))
                self.assertEqual(client.gameplay_action.await_args_list[0], client.gameplay_action.await_args_list[1])
                host.queue_guest_save.assert_called_once_with(owner, pawn)

    async def test_resident_throw_receipt_retires_guest_queue_head(self):
        session, epoch, scope, owner, operation = (char * 32 for char in "12345")
        pawn = f"Player_FP_C {OBSERVATORY}.Observitory_P:PersistentLevel.Player_FP_C_3"
        item, projectile_class = next(iter(native_flare.CLASSES.items()))
        guid = "A" * 32
        body = f"{guid}|{item}|2|0|-1|10.000,20.000,30.000|0.000,90.000,0.000"
        request = native_flare.ThrowableInput((session, epoch, scope, OBSERVATORY, pawn), 14, body)
        projectile = f"{OBSERVATORY}.Observitory_P:PersistentLevel.{projectile_class}_44"
        evidence = {"status": "accepted", "map": OBSERVATORY, "pawn": pawn, "guid": guid,
                    "before": 2, "after": 1, "class_path": item, "projectile": projectile, "toss": "0"}
        bridge = SimpleNamespace(local_bridge=object(), command=AsyncMock())
        host = SimpleNamespace(resident_native_host=True, last_game={"save_scope": scope},
                               party={"players": {owner: {"downed": False}}, "pending_spawns": set()},
                               queue_guest_save=Mock())
        visit = SimpleNamespace(area=OBSERVATORY, pawn=pawn)
        for lost_reply in (False, True):
            with self.subTest(lost_reply=lost_reply):
                bridge.command.reset_mock()
                host.queue_guest_save.reset_mock()
                bridge.command.side_effect = ([LocalCommandReplyUnavailable("reply lost"), evidence]
                                              if lost_reply else [evidence])
                with patch.object(native_flare.native_guest_inventory.HostSnapshots, "visit", return_value=visit):
                    result = await native_flare.perform_resident(host, bridge, "guest", owner, operation, request.target)
                self.assertTrue(request.verifies(result[native_flare.RESIDENT_RESULT], owner, operation))
                self.assertEqual(result[native_flare.RESIDENT_RESULT]["projectile"], projectile)
                host.queue_guest_save.assert_called_once_with(owner, pawn)
                apply, *reads = bridge.command.await_args_list
                self.assertEqual(apply.args, (native_flare.RESIDENT, scope, OBSERVATORY, owner, pawn, "14", body,
                                              f"op:{operation}"))
                if lost_reply:
                    read, = reads
                    self.assertEqual(read.args, (native_flare.RESIDENT + "-recover", *apply.args[1:]))
                    self.assertEqual(read.kwargs["command_id"], apply.kwargs["command_id"])
                else:
                    self.assertEqual(reads, [])

    async def test_committed_retry_reuses_projectile_and_does_not_throw_again(self):
        operation, epoch, guid = "a" * 32, "b" * 32, "C" * 32
        selection = f"{epoch}@{guid}@0"
        result = {native_flare.PROOF: {"before": 2, "after": 1, "projectile": "original"}}
        host = SimpleNamespace(native_guest=True, native_profile=True, stopping=False, transitioning=False,
            native_checkpoint_unsafe=False, zone_epoch=epoch, last_seen=time.monotonic(), last_game={"state": "hosting"},
            native_recipients=lambda: {"guest": {"connected": True, "pawn": "stock_pawn"}},
            party={"players": {"guest": {"downed": False}}, "pending_spawns": {}, "receipts": {"guest": [
                {"id": operation, "request": [native_flare.ACTION, selection, None], "result": result},
            ]}})
        bridge = SimpleNamespace(command=AsyncMock())
        self.assertEqual(await native_flare.perform(host, bridge, "guest", selection, operation), result)
        bridge.command.assert_not_awaited()
