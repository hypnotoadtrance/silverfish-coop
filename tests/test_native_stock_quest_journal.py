import unittest
from types import SimpleNamespace
from unittest.mock import AsyncMock, Mock, patch

from tools.silverfish import native_stock_quest_journal as journal
from tools.silverfish.travel import CROSSROADS, OBSERVATORY


NONCE = "a" * 32
VISIT = "b" * 32
NEXT_VISIT = "c" * 32
QUESTS = [
    (journal.ROW, "Jmr_CrossRoads", "1", "3"),
    (journal.ROW, "Clt_StolenBag", "-10", "2"),
]


def wire(*records):
    return "".join("\t".join(record) + "\n" for record in records)


def captured(*records):
    return wire((journal.REPLY, "1", NONCE, "hosting", OBSERVATORY, "-", "accepted", "captured", "-"),
                (journal.HEADER, str(len(records))), *records)


def projected(*records, area=OBSERVATORY, visit=VISIT, nonce=NONCE):
    count = str(len(records))
    return wire((journal.REPLY, "1", nonce, "connected", area, visit, "accepted", "applied", count),
                (journal.HEADER + "-guest", visit, count), *records)


class StockQuestJournalTests(unittest.IsolatedAsyncioTestCase):
    def test_host_capture_round_trips_to_guest_and_empty_journal(self):
        host_fields = (NONCE, journal.CAPTURE, OBSERVATORY)
        for records, rows, encoded in (
            (QUESTS, {"Jmr_CrossRoads": [1, 3], "Clt_StolenBag": [-10, 2]},
             "Clt_StolenBag|-10|2,Jmr_CrossRoads|1|3"),
            ([], {}, "-"),
        ):
            with self.subTest(encoded=encoded):
                host = journal.parse_reply(captured(*records), host_fields)[journal.KEY]
                self.assertEqual(host, {"map": OBSERVATORY, "rows": rows})
                payload = journal._encode(host["rows"])
                self.assertEqual(payload, encoded)
                guest_fields = (NONCE, journal.PROJECT, VISIT, OBSERVATORY, payload)
                guest = journal.parse_reply(projected(*records), guest_fields)[journal.KEY]
                self.assertEqual(guest, {**host, "epoch": VISIT})

    def test_rejects_malformed_quest_rows_and_count(self):
        fields = (NONCE, journal.CAPTURE, OBSERVATORY)
        for records in (
            [QUESTS[0], QUESTS[0]],
            [(journal.ROW, "Bad/Quest", "1", "2")],
            [(journal.ROW, "Jmr_CrossRoads", "+1", "3")],
            [(journal.ROW, "Jmr_CrossRoads", "2147483648", "3")],
            [(journal.ROW, "Jmr_CrossRoads", "1", "0")],
        ):
            with self.subTest(records=records), self.assertRaisesRegex(RuntimeError, "invalid quest"):
                journal.parse_reply(captured(*records), fields)
        wrong_count = captured(*QUESTS).replace(f"{journal.HEADER}\t2\n", f"{journal.HEADER}\t1\n")
        with self.assertRaisesRegex(RuntimeError, "requested world"):
            journal.parse_reply(wrong_count, fields)

    def test_rejects_guest_receipts_for_another_request_or_projection(self):
        fields = (NONCE, journal.PROJECT, VISIT, OBSERVATORY, "Clt_StolenBag|-10|2,Jmr_CrossRoads|1|3")
        for raw, reason in (
            (projected(*QUESTS, nonce="d" * 32), "identify the request"),
            (projected(*QUESTS, visit=NEXT_VISIT), "match its visit"),
            (projected(*QUESTS, area=CROSSROADS), "match its visit"),
            (projected(QUESTS[0], (journal.ROW, "Clt_StolenBag", "1", "2")), "did not match the host rows"),
        ):
            with self.subTest(reason=reason), self.assertRaisesRegex(RuntimeError, reason):
                journal.parse_reply(raw, fields)

    async def test_guest_applies_once_per_current_visit_and_ignores_stale_host_frame(self):
        frame = {"map": OBSERVATORY, "epoch": VISIT, "rows": {"Jmr_CrossRoads": [1, 3]}}
        scope = Mock(return_value=(NONCE, VISIT, OBSERVATORY, "a" * 32))
        client = SimpleNamespace(stock_interaction_scope=scope, gameplay_seen=10.,
                                 gameplay={"host_world": {journal.KEY: frame}},
                                 bridge=Mock(command=AsyncMock()), control=Mock())
        view = journal.GuestView()

        with patch.object(journal.time, "monotonic", return_value=10.1):
            await view.refresh(client)
            await view.refresh(client)
            scope.return_value = NONCE, NEXT_VISIT, OBSERVATORY, "a" * 32
            await view.refresh(client)
            self.assertEqual(client.bridge.command.await_count, 1)
            client.bridge.command.assert_awaited_with(journal.PROJECT, VISIT, OBSERVATORY, "Jmr_CrossRoads|1|3", timeout=1)

            frame["epoch"] = NEXT_VISIT
            await view.refresh(client)
            self.assertEqual(client.bridge.command.await_count, 2)
            client.bridge.command.assert_awaited_with(journal.PROJECT, NEXT_VISIT, OBSERVATORY,
                                                      "Jmr_CrossRoads|1|3", timeout=1)
