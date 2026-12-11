import time
import unittest
from types import SimpleNamespace
from unittest.mock import AsyncMock

from tools.silverfish import native_stock_reputation as reputation


SESSION = "a" * 32
VISIT = "b" * 32
SAVE = "c" * 32
AREA = "/Game/Classes/Maps/Observatory"
PAWN = f"Player_FP_C {AREA}.PersistentLevel.Player_FP_C_0"


class NativeStockReputationTests(unittest.IsolatedAsyncioTestCase):
    def test_complete_snapshot_distinguishes_missing_zero_and_signed_values(self):
        self.assertEqual(reputation.parse_status("-", "-"), ("-", "-"))
        self.assertEqual(reputation.parse_status("Rep_Fae:-1000,Rep_Loner:0", "3:50"),
                         ("Rep_Fae:-1000,Rep_Loner:0", "3:50"))
        for flags, bonuses in (
            ("", "-"), ("Rep_Fae:1,Rep_FAE:2", "-"), ("XP:2", "-"),
            ("Rep_Fae:-2147483649", "-"), ("Rep_Fae:+1", "-"), ("Rep_Fae:1,", "-"),
            ("-", "256:1"), ("-", "3:1,3:2"), ("-", "3:2147483648"),
        ):
            with self.subTest(flags=flags, bonuses=bonuses):
                self.assertIsNone(reputation.parse_status(flags, bonuses))

    def test_receipt_requires_exact_private_save_and_visit(self):
        fields = (SAVE, reputation.PROJECT, SESSION, VISIT, AREA, PAWN, SAVE)
        reply = "\t".join((reputation.REPLY, "1", fields[0], *fields[2:], "accepted", "-")) + "\n"
        reputation.parse_reply(reply, fields)
        with self.assertRaisesRegex(RuntimeError, "another visit"):
            reputation.parse_reply(reply.replace(VISIT, "d" * 32), fields)
        with self.assertRaisesRegex(RuntimeError, "stock_refused"):
            reputation.parse_reply(reply.replace("accepted\t-", "error\tstock_refused"), fields)

    async def test_guest_projects_each_change_once_and_ignores_stale_visits(self):
        guest = reputation.GuestReputation()
        frame = {"session": SESSION, "visit": "d" * 32, "map": AREA, "flags": "-", "bonuses": "-"}
        client = SimpleNamespace(
            gameplay={reputation.FRAME: frame}, gameplay_seen=time.monotonic(), last_game={"save_scope": SAVE},
            stock_interaction_scope=lambda: (SESSION, VISIT, AREA, PAWN),
            bridge=SimpleNamespace(command=AsyncMock()),
        )
        await guest.sync(client, True)
        client.bridge.command.assert_not_awaited()
        frame.update(visit=VISIT, flags="Rep_Loner:1100", bonuses="7:50")
        await guest.sync(client, True)
        await guest.task
        await guest.sync(client, True)
        client.bridge.command.assert_awaited_once_with(
            reputation.PROJECT, SESSION, VISIT, AREA, PAWN, SAVE, catalog_body=b"Rep_Loner:1100\n7:50\n",
            update_status=False, timeout=2, skip_if_busy=True,
        )
        client.stock_join_generation = 1
        await guest.sync(client, True)
        self.assertIsNotNone(guest.task)
        client.stock_join_generation = 2
        await guest.task
        self.assertEqual(client.bridge.command.await_count, 1)
        await guest.sync(client, True)
        await guest.task
        await guest.sync(client, True)
        self.assertEqual(client.bridge.command.await_count, 2)
        self.assertEqual(client.bridge.command.await_args_list[0], client.bridge.command.await_args_list[1])
        frame.update(flags="-", bonuses="-")
        await guest.sync(client, True)
        await guest.task
        self.assertEqual(client.bridge.command.await_args.kwargs["catalog_body"], b"-\n-\n")
        await guest.sync(client, False)
        self.assertIsNone(guest.scope)
        self.assertIsNone(guest.task)
