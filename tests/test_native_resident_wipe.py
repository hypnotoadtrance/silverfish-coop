import unittest
from unittest.mock import AsyncMock
from types import SimpleNamespace

from tools.silverfish import native_resident_party as recovery
from tools.silverfish import native_resident_wipe as wipe
from tools.silverfish import party

from tests.test_native_resident_party import (
    AREA, BRIDGE, EPOCH, HOST_PAWN, HOST_VISIT, LOCAL_GUEST_PAWN, NEAR, NEAR_PAWN, OPERATION, SAVE, SESSION,
    PartyHost,
)


IDENTIFIER = "9" * 32
HOST_ITEM, GUEST_ITEM, LOCKED = "A" * 32, "B" * 32, "C" * 32
ANCHOR = ["rest", f"SavePoint_BP_C {AREA}.Observitory_P:PersistentLevel.SavePoint_BP_C_3",
          "arrow", "SavePoint_BP_C_3-Bed", "1", "2", "3", "0", "90", "0", "1", "0", "0", "1"]
POSITIONS = {"host": (HOST_PAWN, ["1", "2", "3", "100"]), NEAR: (NEAR_PAWN, ["116", "2", "3", "100"])}


class WipeDraftTests(unittest.TestCase):
    def setUp(self):
        self.draft = wipe.Draft(IDENTIFIER, (AREA, SAVE, HOST_VISIT), EPOCH,
                                {"host": wipe.Binding(HOST_PAWN, "1"), NEAR: wipe.Binding(NEAR_PAWN, "2")},
                                wipe.Rules(2, False, False))
        self.draft.capture("host", {HOST_ITEM: "selectable", LOCKED: "locked"})
        self.draft.capture(NEAR, {GUEST_ITEM: "selectable"})

    def test_rejects_cross_owner_forced_and_changed_choices(self):
        self.assertRaisesRegex(party.RuleError, "selection_refused",
                               self.draft.confirm, NEAR, OPERATION, [HOST_ITEM])
        self.assertRaisesRegex(party.RuleError, "selection_refused",
                               self.draft.confirm, "host", OPERATION, [LOCKED])
        self.assertTrue(self.draft.confirm(NEAR, OPERATION, [GUEST_ITEM]))
        self.assertFalse(self.draft.confirm(NEAR, SESSION, [GUEST_ITEM]))
        self.assertRaisesRegex(party.RuleError, "selection_already_confirmed",
                               self.draft.confirm, NEAR, SESSION, ())
        self.assertEqual(self.draft.view("host")["confirmed"], None)
        self.assertEqual(self.draft.view(NEAR)["confirmed"], [GUEST_ITEM])
        self.assertRaisesRegex(party.RuleError, "prepare_unconfirmed",
                               self.draft.prepare, "host", (HOST_ITEM,))
        self.assertFalse(self.draft.can_commit)

        self.draft.confirm("host", SESSION, [HOST_ITEM])
        self.draft.prepare("host", (HOST_ITEM,))
        self.assertFalse(self.draft.can_commit)
        self.draft.prepare(NEAR, (GUEST_ITEM,))
        self.assertTrue(self.draft.can_commit)

    def test_preserve_layout_still_requires_each_continue(self):
        self.draft.rules = wipe.Rules(None, False, False)
        self.assertRaisesRegex(party.RuleError, "selection_refused",
                               self.draft.confirm, "host", OPERATION, [HOST_ITEM])
        self.draft.confirm("host", OPERATION, ())
        self.assertFalse(self.draft.confirmed)
        self.draft.confirm(NEAR, OPERATION, ())
        self.assertTrue(self.draft.confirmed)
        self.assertFalse(self.draft.can_commit)


class HostWipeTests(unittest.IsolatedAsyncioTestCase):
    async def test_guest_continue_keeps_party_downed_until_both_prepare(self):
        host = PartyHost()
        host.recipients = {NEAR: host.recipients[NEAR]}
        host.resident_party = recovery.HostRecovery()
        visit = (AREA, SAVE, HOST_VISIT)
        host.resident_party.visit = visit
        host.resident_party.casualties = {"host": recovery.Casualty(HOST_PAWN, "1", "downed"),
                                          NEAR: recovery.Casualty(NEAR_PAWN, "2", "downed")}
        for owner in host.roles().values():
            host.party["players"][owner].update(downed=True, health=0)
        host.party["wipe"] = {"id": IDENTIFIER, "roster": list(host.roles().values())}
        worker = wipe.HostWipe()
        selected = None

        async def command(action, area, scope, serial, owner, pawn, identifier, verb, argument, **kwargs):
            self.assertEqual((action, area, scope, serial, identifier), (wipe.HOST, *visit, IDENTIFIER))
            if verb == "inspect":
                return wipe.Rules(1, False, False)
            if verb == "capture":
                return {(HOST_ITEM if owner == "host" else GUEST_ITEM): "selectable"}
            if verb == "poll":
                return selected
            if verb == "recover":
                return ANCHOR, POSITIONS
            return True

        bridge = SimpleNamespace(input_namespace=BRIDGE, command=AsyncMock(side_effect=command))

        async def step(count=1):
            for _ in range(count):
                worker.retry_at = 0
                await worker.advance(host, bridge)

        def verbs():
            return [entry.args[-2] for entry in bridge.command.await_args_list]

        await step(3)
        choose = f"{EPOCH}@{IDENTIFIER}@{GUEST_ITEM}"
        worker.action(host, NEAR, wipe.CHOOSE, OPERATION, choose)
        await step(4)
        self.assertNotIn("recover", verbs())
        self.assertEqual(worker.view(host, NEAR)["awaiting"], 1)
        self.assertTrue(host.party["players"]["host"]["downed"])
        selected = ("7", (HOST_ITEM,))
        await step(3)
        self.assertNotIn("recover", verbs())
        self.assertTrue(host.party["players"][NEAR]["downed"])
        worker.action(host, NEAR, wipe.PREPARED, OPERATION, choose)
        await step()
        self.assertEqual(verbs().count("recover"), 1)
        self.assertFalse(host.party["players"]["host"]["downed"])
        self.assertEqual(worker.view(host, NEAR)["recovery"], [ANCHOR, POSITIONS[NEAR][1]])
        self.assertIsNotNone(host.party["wipe"])

        worker.action(host, NEAR, wipe.ARRIVED, OPERATION, f"{EPOCH}@{IDENTIFIER}@-")
        for wound in host.resident_party.casualties.values():
            wound.applied = "standing"
        await step()
        self.assertIsNone(host.party["wipe"])
        self.assertEqual(verbs().count("close"), 1)


class GuestWipeTests(unittest.IsolatedAsyncioTestCase):
    async def test_applies_recovery_after_local_plan_and_retries_failed_report(self):
        frame = {"session": SESSION, "epoch": EPOCH, "map": AREA, "id": IDENTIFIER,
                 "limit": 1, "confirmed": [GUEST_ITEM], "awaiting": 0, "drop": False, "lose": False}
        commands = []

        async def command(action, session, epoch, area, save, pawn, identifier, verb, argument, **kwargs):
            self.assertEqual((action, session, epoch, area, save, pawn, identifier),
                             (wipe.GUEST, SESSION, EPOCH, AREA, SAVE, LOCAL_GUEST_PAWN, IDENTIFIER))
            commands.append(verb)
            return True

        async def relay(action, operation, target):
            if action == wipe.ARRIVED and commands.count("failed") == 0:
                commands.append("failed")
                raise TimeoutError("receipt lost")
            return {"wipe_id": IDENTIFIER, "action": action}

        client = SimpleNamespace(stock_interaction_scope=lambda: (SESSION, EPOCH, AREA, LOCAL_GUEST_PAWN),
                                 last_game={"save_scope": SAVE}, gameplay={wipe.FRAME: frame},
                                 gameplay_seen=wipe.time.monotonic(), invite={"character_id": NEAR},
                                 bridge=SimpleNamespace(input_namespace=BRIDGE, command=AsyncMock(side_effect=command)),
                                 gameplay_action=AsyncMock(side_effect=relay), control=SimpleNamespace(event=lambda *a, **k: None))
        worker = wipe.GuestWipe()
        await worker.sync(client)
        self.assertEqual(commands, ["capture", "show", "prepare"])

        frame["recovery"] = [ANCHOR, POSITIONS[NEAR][1]]
        self.assertTrue(worker.blocks_projection(client))
        worker.retry_at = 0
        await worker.sync(client)
        worker.retry_at = 0
        await worker.sync(client)
        self.assertEqual(commands, ["capture", "show", "prepare", "recover", "close", "failed"])
        self.assertFalse(worker.blocks_projection(client))
        self.assertTrue(worker.arrived)


class WipeReceiptTests(unittest.TestCase):
    def test_host_receipt_only_accepts_exact_id_and_unique_owners(self):
        req = (OPERATION, wipe.HOST, AREA, SAVE, HOST_VISIT, "host", HOST_PAWN, IDENTIFIER, "recover", "-")
        header = "\t".join((wipe.REPLY, "1", OPERATION, wipe.HOST, IDENTIFIER, "recover", "recovered", "-"))
        member = "\t".join(("member", "host", HOST_PAWN, *POSITIONS["host"][1]))
        rows = "\n".join((header, "\t".join(ANCHOR), member)) + "\n"
        self.assertEqual(wipe.parse_reply(rows, req), (ANCHOR, {"host": POSITIONS["host"]}))
        self.assertRaisesRegex(RuntimeError, "invalid owner", wipe.parse_reply, rows + member + "\n", req)
        self.assertRaisesRegex(RuntimeError, "did not identify", wipe.parse_reply, rows.replace(IDENTIFIER, SAVE), req)
