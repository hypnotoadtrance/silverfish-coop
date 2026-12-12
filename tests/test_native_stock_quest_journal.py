import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import AsyncMock, Mock, call, patch
from uuid import UUID

from tools.silverfish import (
    native_board_contract as board, native_inventory_layout as layout, native_stock_quest_journal as journal, party, runtime,
)
from tools.silverfish.local_bridge import LocalCommandDeferred, LocalCommandNotSubmitted, LocalCommandReplyUnavailable
from tools.silverfish.travel import CROSSROADS, OBSERVATORY


NONCE = "a" * 32
VISIT = "b" * 32
NEXT_VISIT = "c" * 32
SESSION = "d" * 32
CHARACTER = "12345678-1234-4234-8234-123456789abc"
PHOTO_MAP = "/Game/Classes/Maps/Maps_OverWorld/Quarry_01_P"
PHOTO_LEVEL = f"{PHOTO_MAP}.Quarry_01_P:PersistentLevel"
PHOTO_PAWN = f"Player_FP_C {PHOTO_LEVEL}.Player_FP_C_2"
PHOTO_SOURCE = f"{PHOTO_LEVEL}.StaticMeshActor_1147", "CameraTarget_BP", "Photo_BrnzQuarry"
PHOTO_BODY = "|".join(PHOTO_SOURCE)
PHOTO_SCOPE = SESSION, VISIT, CHARACTER.replace("-", ""), PHOTO_MAP, PHOTO_PAWN
PHOTO_NATIVE_VISIT = 17
PHOTO_BINDING = str(PHOTO_NATIVE_VISIT), CHARACTER, PHOTO_PAWN
QUESTS = [
    (journal.ROW, "Jmr_CrossRoads", "1", "3"),
    (journal.ROW, "Clt_StolenBag", "-10", "2"),
]


def wire(*records):
    return "".join("\t".join(record) + "\n" for record in records)


def captured(*records):
    return wire((journal.REPLY, "1", NONCE, "hosting", OBSERVATORY, "-", "accepted", "captured", "-"),
                (journal.HEADER, str(len(records))), *records)


def projected(*records, area=OBSERVATORY, visit=VISIT, nonce=NONCE, status="applied"):
    count = str(len(records))
    return wire((journal.REPLY, "1", nonce, "connected", area, visit, "accepted", status, count),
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

    def test_dialogue_flags_share_the_quest_frame_and_require_exact_readback(self):
        flags = [(journal.FLAG_ROW, "Topic_Community", "7"), (journal.FLAG_ROW, "CustomStory_Reset", "-")]
        records = [*QUESTS, *flags]
        host = journal.parse_reply(captured(*records), (NONCE, journal.CAPTURE, OBSERVATORY))[journal.KEY]
        self.assertEqual(host["flags"], {"Topic_Community": 7, "CustomStory_Reset": None})
        payload = journal._encode(host["rows"], flags=host["flags"])
        fields = (NONCE, journal.PROJECT, VISIT, OBSERVATORY, payload)
        self.assertEqual(journal.parse_reply(projected(*records), fields)[journal.KEY], {**host, "epoch": VISIT})
        with self.assertRaises(RuntimeError):
            journal.parse_reply(projected(*QUESTS, flags[1], status="partial"), fields)
        for invalid in (
            [(journal.FLAG_ROW, "Player_Debt", "1")],
            [(journal.FLAG_ROW, "SFCoop_DialogueFlag_Test", "1")],
            [(journal.FLAG_ROW, "customstory_reset", "1"), flags[1]],
            [(journal.FLAG_ROW, "Topic_Community", "9999999999")],
        ):
            with self.subTest(invalid=invalid), self.assertRaises(RuntimeError):
                journal.parse_reply(captured(*invalid), (NONCE, journal.CAPTURE, OBSERVATORY))

    def test_dialogue_effect_reports_share_existing_visit_and_operation_proof(self):
        prefix = (journal.DIALOGUE, *PHOTO_SCOPE, "12")
        for body in ("!flags|CustomStory_Stage:3,CustomStory_Met:0,CustomStory_Standing:-2",
                     "!flagset|CustomStory_Standing:-4", "!flagadd|CustomStory_Standing:3", "!rep|1:9,8:-4"):
            with self.subTest(body=body):
                record = journal.parse_dialogue_input("\t".join((*prefix, body)).encode("ascii"))
                self.assertEqual(record.scope, PHOTO_SCOPE)
                self.assertEqual(record.target, f"{SESSION}@{VISIT}@12@{body}")
                fields = (NONCE, journal.DIALOGUE, PHOTO_MAP, "e" * 32, body, *PHOTO_BINDING)
                reply = wire((journal.DIALOGUE + "-reply", "1", NONCE, *fields[2:], "already-applied"))
                self.assertEqual(journal.parse_dialogue_reply(reply, fields),
                                 {journal.DIALOGUE_RESULT: "already-applied"})
        for body in (
            "!flags|player_cash:3", "!flags|rep_Strangers:1", "!flags|Marker:-0", "!flags|Marker:+2",
            "!flags|Topic:1,topic:2", "!flags|Marker:2147483648", "!rep|1:0", "!rep|1:3,1:-4", "!rep|256:5",
            "!rep|01:4", "!rep|1:5,", "!flags|", "!flags|none:3",
        ):
            with self.subTest(body=body):
                self.assertIsNone(journal.parse_dialogue_input("\t".join((*prefix, body)).encode("ascii")))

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
            (projected(*QUESTS, status="partial"), "partial readback"),
            (projected(QUESTS[0], (journal.ROW, "Clt_StolenBag", "1", "2")), "did not match the host rows"),
        ):
            with self.subTest(reason=reason), self.assertRaisesRegex(RuntimeError, reason):
                journal.parse_reply(raw, fields)

    def test_mounted_template_receipt_can_omit_only_unavailable_mounted_rows(self):
        template = "/CustomCampaign/Quests/SharedQuests.SharedQuests"
        mounted = (journal.ROW, "CustomContact", "2", "4", template)
        host = journal.parse_reply(captured(*QUESTS, mounted), (NONCE, journal.CAPTURE, OBSERVATORY))[journal.KEY]
        self.assertEqual(host["templates"], {"CustomContact": template})
        body = (journal._encode(host["rows"], host["templates"]) + "\n").encode("ascii")
        fields = (NONCE, journal.PROJECT, VISIT, OBSERVATORY, "body")
        full = journal.parse_reply(projected(*QUESTS, mounted), fields, body)[journal.KEY]
        self.assertEqual(full, {**host, "epoch": VISIT})
        partial = journal.parse_reply(projected(*QUESTS, status="partial"), fields, body)[journal.KEY]
        self.assertEqual(partial, {"map": OBSERVATORY, "epoch": VISIT, "partial": True,
                          "rows": {"Jmr_CrossRoads": [1, 3], "Clt_StolenBag": [-10, 2]}})
        for records in ((QUESTS[0],), (QUESTS[0], (*mounted[:-1], template + "Other"))):
            with self.subTest(records=records), self.assertRaisesRegex(RuntimeError, "partial readback"):
                journal.parse_reply(projected(*records, status="partial"), fields, body)
        for malformed in (None, body[:-1], b"\xff\n", b"\x00\n", b"\n\n"):
            with self.subTest(body=malformed), self.assertRaisesRegex(RuntimeError, "valid request body"):
                journal.parse_reply(projected(*QUESTS, mounted), fields, malformed)

    def test_runtime_display_round_trips_alongside_table_backed_rows(self):
        source = "~2;Caf%C3%A9%3B marker;Guide;-;1;One%2C two%0AThree;1;-;0"
        runtime_row = (journal.ROW, "RuntimeQuest", "1", "2", source)
        table = "/CustomCampaign/Quests/SharedQuests.SharedQuests"
        mounted = (journal.ROW, "MountedQuest", "2", "4", table)
        records = (*QUESTS, mounted, runtime_row)
        host = journal.parse_reply(captured(*records), (NONCE, journal.CAPTURE, OBSERVATORY))[journal.KEY]
        self.assertEqual(host["displays"], {"RuntimeQuest": source})
        self.assertEqual(host["templates"], {"MountedQuest": table})
        body = (journal._encode(host["rows"], host["templates"], host["displays"]) + "\n").encode("ascii")
        fields = (NONCE, journal.PROJECT, VISIT, OBSERVATORY, "body")
        self.assertEqual(journal.parse_reply(projected(*records), fields, body)[journal.KEY], {**host, "epoch": VISIT})
        for damaged in (source + "|surplus", source + ",surplus", source + "é", "~" + "A" * journal.RUNTIME_ROW_LIMIT):
            with self.subTest(source=damaged[:80]), self.assertRaisesRegex(RuntimeError, "invalid quest row"):
                journal.parse_reply(captured((*runtime_row[:-1], damaged)), (NONCE, journal.CAPTURE, OBSERVATORY))
        over_limit = tuple((journal.ROW, f"RuntimeQuest{i}", "1", "2", "~" + "A" * 3000) for i in range(6))
        with self.assertRaisesRegex(RuntimeError, "too much runtime display data"):
            journal.parse_reply(captured(*over_limit), (NONCE, journal.CAPTURE, OBSERVATORY))

    def test_mounted_row_keeps_its_identity_when_using_the_display_fallback(self):
        table = "/Custom-Campaign/Quest-Data/Shared-Quests.Harbor-Quests"
        fallback = "~2;Hidden Contact;Guide;-;1;Reach the hideout.;0;0"
        mounted = (journal.ROW, "CustomContact", "2", "4", table + fallback)
        records = (*QUESTS, mounted)
        host = journal.parse_reply(captured(*records), (NONCE, journal.CAPTURE, OBSERVATORY))[journal.KEY]
        self.assertEqual(host["templates"]["CustomContact"], table)
        self.assertEqual(host["fallbacks"]["CustomContact"], fallback)
        payload = journal._encode(host["rows"], host["templates"], fallbacks=host["fallbacks"])
        self.assertIn(f"CustomContact|2|4|{table}{fallback}", payload)
        fields = (NONCE, journal.PROJECT, VISIT, OBSERVATORY, payload)
        for status in ("partial", "applied"):
            with self.subTest(status=status):
                report = journal.parse_reply(projected(*records, status=status), fields)[journal.KEY]
                self.assertEqual(report["rows"], host["rows"])
                self.assertEqual(report["fallbacks"], host["fallbacks"])
                self.assertIs(report.get("partial", False), status == "partial")
        with self.assertRaisesRegex(RuntimeError, "partial readback"):
            journal.parse_reply(projected(*QUESTS, (*mounted[:-1], table), status="partial"), fields)

    def test_table_backed_fallbacks_share_the_runtime_display_budget(self):
        table = "/CustomCampaign/Quests/SharedQuests.SharedQuests"
        records = tuple((journal.ROW, f"MountedQuest{i}", "1", "2", table + "~" + "A" * 2900) for i in range(6))
        with self.assertRaisesRegex(RuntimeError, "too much runtime display data"):
            journal.parse_reply(captured(*records), (NONCE, journal.CAPTURE, OBSERVATORY))

    async def test_guest_retries_runtime_display_until_local_assets_are_available(self):
        source = (
            "~2;Sample Delivery;Guide;/CustomCampaign/Art/Delivery.Delivery;1;Bring the sample.;0;"
            "1;/CustomCampaign/Items/Sample.Sample_C^1;2;0;0;1;/CustomCampaign/Items/Reward.Reward_C"
        )
        runtime_row = (journal.ROW, "RuntimeQuest", "1", "2", source)
        records = (*QUESTS, runtime_row)
        host = journal.parse_reply(captured(*records), (NONCE, journal.CAPTURE, OBSERVATORY))[journal.KEY]
        payload = journal._encode(host["rows"], displays=host["displays"])

        progress = (journal.ROW, "Jmr_CrossRoads", "2", "3")
        revised_records = (progress, QUESTS[1], runtime_row)
        revised = journal.parse_reply(captured(*revised_records), (NONCE, journal.CAPTURE, OBSERVATORY))[journal.KEY]
        revised_payload = journal._encode(revised["rows"], displays=revised["displays"])

        async def command(action, visit, area, sent, *extra, timeout, skip_if_busy):
            status = "partial" if journal.time.monotonic() < 11.0 else "applied"
            snapshot = revised_records if sent == revised_payload else records
            return journal.parse_reply(projected(*snapshot, status=status), (NONCE, action, visit, area, sent, *extra))

        bridge = Mock(command=AsyncMock(side_effect=command))
        client = SimpleNamespace(stock_interaction_scope=lambda: (NONCE, VISIT, OBSERVATORY, CHARACTER),
                                 last_game={"save_scope": NONCE}, gameplay_seen=10.,
                                 gameplay={"host_world": {journal.KEY: {**host, "epoch": VISIT}}},
                                 bridge=bridge, control=Mock())
        view = journal.GuestView()
        with patch.object(journal.time, "monotonic", return_value=10.1):
            await view.refresh(client)
        client.control.event.assert_not_called()
        self.assertIsNone(view.applied)
        with patch.object(journal.time, "monotonic", return_value=10.3):
            await view.refresh(client)
            self.assertEqual(bridge.command.await_count, 1)
            client.gameplay["host_world"][journal.KEY] = {**revised, "epoch": VISIT}
            await view.refresh(client)
            self.assertEqual(bridge.command.await_count, 2)
        with patch.object(journal.time, "monotonic", return_value=10.4):
            view.settle_activation(client, 12, 1)
            client.gameplay["host_world"][journal.KEY]["activation_revision"] = 1
            await view.refresh(client)
            self.assertEqual(view.activation_receipts, {})
            await view.refresh(client)
            self.assertEqual(bridge.command.await_count, 3)
        with patch.object(journal.time, "monotonic", return_value=11.5):
            await view.refresh(client)
            await view.refresh(client)
        self.assertEqual(view.applied, revised_payload)
        self.assertEqual(bridge.command.await_args_list, [
            call(journal.PROJECT, VISIT, OBSERVATORY, payload, NONCE, CHARACTER, "-", NONCE, timeout=1, skip_if_busy=True),
            call(journal.PROJECT, VISIT, OBSERVATORY, revised_payload, NONCE, CHARACTER, "-", NONCE, timeout=1, skip_if_busy=True),
            call(journal.PROJECT, VISIT, OBSERVATORY, revised_payload, NONCE, CHARACTER, "12", NONCE, timeout=1, skip_if_busy=False),
            call(journal.PROJECT, VISIT, OBSERVATORY, revised_payload, NONCE, CHARACTER, "-", NONCE, timeout=1, skip_if_busy=True),
        ])

    async def test_cached_mounted_quest_progress_settles_before_the_table_reloads(self):
        table = "/CustomCampaign/Quests/SharedQuests.SharedQuests"
        mounted = (journal.ROW, "CustomContact", "2", "4", table)
        records = (*QUESTS, mounted)
        frame = journal.parse_reply(captured(*records), (NONCE, journal.CAPTURE, OBSERVATORY))[journal.KEY]
        frame.update(epoch=VISIT, activation_revision=1)
        payload = journal._encode(frame["rows"], frame["templates"])

        async def command(action, visit, area, sent, *extra, timeout, skip_if_busy):
            status = "partial" if journal.time.monotonic() < 11.0 else "applied"
            return journal.parse_reply(projected(*records, status=status), (NONCE, action, visit, area, sent, *extra))

        client = SimpleNamespace(stock_interaction_scope=lambda: (SESSION, VISIT, OBSERVATORY, PHOTO_PAWN),
                                 last_game={"save_scope": NONCE}, gameplay_seen=10.,
                                 gameplay={"host_world": {journal.KEY: frame}},
                                 bridge=Mock(command=AsyncMock(side_effect=command)), control=Mock())
        view = journal.GuestView()
        with patch.object(journal.time, "monotonic", return_value=10.1):
            view.settle_activation(client, 7, 1)
            await view.refresh(client)
            self.assertFalse(view.activation_receipts)
            self.assertIsNone(view.applied)
            client.control.event.assert_not_called()
            await view.refresh(client)
            client.bridge.command.assert_awaited_once_with(
                journal.PROJECT, VISIT, OBSERVATORY, payload, NONCE, PHOTO_PAWN, "7", SESSION, timeout=1, skip_if_busy=False)
        with patch.object(journal.time, "monotonic", return_value=11.2):
            await view.refresh(client)
        self.assertEqual(view.applied, payload)
        self.assertEqual(client.bridge.command.await_count, 2)
        client.bridge.command.assert_awaited_with(journal.PROJECT, VISIT, OBSERVATORY, payload, NONCE, PHOTO_PAWN,
                                                  "-", SESSION, timeout=1, skip_if_busy=True)

    async def test_large_guest_projection_retries_when_a_mounted_table_is_missing(self):
        rows = {f"CustomContact{i}": [2, 4] for i in range(30)}
        templates = {name: "/CustomCampaign/Quests/SharedQuests.SharedQuests" for name in rows}
        frame = {"map": OBSERVATORY, "epoch": VISIT, "rows": rows, "templates": templates}
        client = SimpleNamespace(stock_interaction_scope=lambda: (NONCE, VISIT, OBSERVATORY, CHARACTER),
                                 last_game={"save_scope": NONCE},
                                 gameplay_seen=10., gameplay={"host_world": {journal.KEY: frame}},
                                 bridge=Mock(command=AsyncMock(side_effect=[{journal.KEY: {"partial": True}}, {}])),
                                 control=Mock())
        view = journal.GuestView()
        payload = journal._encode(rows, templates)
        self.assertGreater(len(payload), 1024)
        with patch.object(journal.time, "monotonic", return_value=10.1):
            await view.refresh(client)
            await view.refresh(client)
        self.assertIsNone(view.applied)
        with patch.object(journal.time, "monotonic", return_value=11.2):
            await view.refresh(client)
        self.assertEqual(view.applied, payload)
        expected = call(journal.PROJECT, VISIT, OBSERVATORY, "body", NONCE, CHARACTER, "-", NONCE, timeout=1, skip_if_busy=True,
                        catalog_body=(payload + "\n").encode("ascii"))
        self.assertEqual(client.bridge.command.await_args_list, [expected, expected])

    async def test_guest_reapplies_previous_frame_after_a_partial_projection(self):
        rows = {"Jmr_CrossRoads": [1, 3]}
        previous = {"map": OBSERVATORY, "epoch": VISIT, "rows": rows}
        name = "MountedContact"
        partial = {**previous, "rows": {**rows, name: [2, 4]},
                   "templates": {name: "/CustomCampaign/Quests/SharedQuests.SharedQuests"},
                   "fallbacks": {name: "~2;Contact;Guide;-;1;Description;0;0"}}
        world = {journal.KEY: previous}
        command = AsyncMock(side_effect=[{}, {journal.KEY: {"partial": True}}, {}])
        client = SimpleNamespace(stock_interaction_scope=lambda: (NONCE, VISIT, OBSERVATORY, CHARACTER),
                                 last_game={"save_scope": NONCE}, gameplay_seen=10., gameplay={"host_world": world},
                                 bridge=Mock(command=command), control=Mock())
        view = journal.GuestView()
        with patch.object(journal.time, "monotonic", return_value=10.1):
            await view.refresh(client)
            world[journal.KEY] = partial
            await view.refresh(client)
        self.assertIsNone(view.applied)
        world[journal.KEY] = previous
        with patch.object(journal.time, "monotonic", return_value=11.2):
            await view.refresh(client)
        self.assertEqual(command.await_count, 3)
        self.assertEqual(command.await_args_list[0], command.await_args_list[2])

    async def test_guest_reapplies_previous_frame_only_if_the_failed_projection_may_have_applied(self):
        first = {"map": OBSERVATORY, "epoch": VISIT, "rows": {"Jmr_CrossRoads": [1, 3]}}
        second = dict(first, rows={"Jmr_CrossRoads": [2, 3]})
        for failure in (LocalCommandReplyUnavailable, LocalCommandNotSubmitted):
            with self.subTest(failure=failure):
                world = {journal.KEY: first}
                applied = None

                async def project(action, visit, area, payload, *scope, timeout, skip_if_busy):
                    nonlocal applied
                    if payload == "Jmr_CrossRoads|2|3":
                        if failure is LocalCommandReplyUnavailable:
                            applied = payload
                        raise failure("projection did not return a receipt")
                    applied = payload
                    return {journal.KEY: first}

                command = AsyncMock(side_effect=project)
                client = SimpleNamespace(stock_interaction_scope=lambda: (SESSION, VISIT, OBSERVATORY, PHOTO_PAWN),
                                         last_game={"save_scope": NONCE}, gameplay_seen=10., gameplay={"host_world": world},
                                         bridge=SimpleNamespace(command=command), control=Mock())
                view = journal.GuestView()
                with patch.object(journal.time, "monotonic", return_value=10.1) as clock:
                    await view.refresh(client)
                    world[journal.KEY] = second
                    await view.refresh(client)
                    clock.return_value = 10.5
                    await view.refresh(client)
                    self.assertEqual(command.await_count, 2)
                    world[journal.KEY] = first
                    await view.refresh(client)

                self.assertEqual(applied, "Jmr_CrossRoads|1|3")
                self.assertEqual(command.await_count, 3 if failure is LocalCommandReplyUnavailable else 2)

    async def test_guest_applies_the_same_journal_to_a_replacement_save(self):
        frame = {"map": OBSERVATORY, "epoch": VISIT, "rows": {"Jmr_CrossRoads": [-10, 2]}}
        for first_reply in (None, LocalCommandReplyUnavailable("old save lost its reply")):
            with self.subTest(first_reply=first_reply):
                scope = NONCE, VISIT, OBSERVATORY, PHOTO_PAWN
                save, replacement = "b" * 32, "c" * 32
                views = []

                async def project(*args, **options):
                    views.append((args[4], args[5], args[7], args[3]))
                    if len(views) == 1:
                        client.last_game["save_scope"] = replacement
                        if first_reply:
                            raise first_reply
                    return {journal.KEY: frame}

                client = SimpleNamespace(stock_interaction_scope=lambda: scope, last_game={"save_scope": save},
                                         gameplay_seen=10., gameplay={"host_world": {journal.KEY: frame}},
                                         bridge=SimpleNamespace(command=project), control=Mock())
                view = journal.GuestView()
                with patch.object(journal.time, "monotonic", return_value=10.1):
                    await view.refresh(client)
                    self.assertIsNone(view.applied)
                    await view.refresh(client)
                    await view.refresh(client)
                self.assertEqual(view.applied, "Jmr_CrossRoads|-10|2")
                self.assertEqual(views, [(save, PHOTO_PAWN, NONCE, view.applied), (replacement, PHOTO_PAWN, NONCE, view.applied)])
                client.control.event.assert_not_called()

    async def test_busy_bridge_retries_only_the_latest_background_journal(self):
        frame = {"map": OBSERVATORY, "epoch": VISIT, "rows": {"Jmr_CrossRoads": [1, 3]}}
        command = AsyncMock(side_effect=[{}, LocalCommandDeferred("busy"), {}])
        client = SimpleNamespace(stock_interaction_scope=lambda: (SESSION, VISIT, OBSERVATORY, PHOTO_PAWN),
                                 last_game={"save_scope": NONCE}, gameplay_seen=10.,
                                 gameplay={"host_world": {journal.KEY: frame}}, bridge=Mock(command=command), control=Mock())
        view = journal.GuestView()
        with patch.object(journal.time, "monotonic", return_value=10.1):
            await view.refresh(client)
            frame["rows"]["Jmr_CrossRoads"] = [2, 3]
            await view.refresh(client)
            self.assertEqual(view.applied, "Jmr_CrossRoads|1|3")
            frame["rows"]["Jmr_CrossRoads"] = [-10, 3]
            await view.refresh(client)
        self.assertEqual(view.applied, "Jmr_CrossRoads|-10|3")
        command.assert_awaited_with(journal.PROJECT, VISIT, OBSERVATORY, view.applied, NONCE, PHOTO_PAWN,
                                    "-", SESSION, timeout=1, skip_if_busy=True)
        client.control.event.assert_not_called()

    async def test_pawn_and_map_names_count_toward_the_inline_byte_limit(self):
        map_path = "/Game/Maps/" + "M" * 160
        pawn = "Player_FP_C " + map_path + "." + "A" * 160 + ":PersistentLevel.Player_FP_C_2"
        page = "#Expedition;Expedition;" + "x" * 990
        frame = {"map": map_path, "epoch": VISIT, "rows": {}, "notes": [page]}
        command = AsyncMock(return_value={})
        client = SimpleNamespace(stock_interaction_scope=lambda: (SESSION, VISIT, map_path, pawn),
                                 last_game={"save_scope": NONCE}, gameplay_seen=10.,
                                 gameplay={"host_world": {journal.KEY: frame}}, bridge=Mock(command=command), control=Mock())
        self.assertLess(len(page), 1024)
        with patch.object(journal.time, "monotonic", return_value=10.1):
            await journal.GuestView().refresh(client)
        command.assert_awaited_once_with(journal.PROJECT, VISIT, map_path, "body", NONCE, pawn, "-", SESSION,
                                         timeout=1, skip_if_busy=True, catalog_body=(page + "\n").encode("ascii"))

    async def test_bridge_dispatches_journal_catalog_in_memory(self):
        body = b"Jmr_CrossRoads|1|3\n"

        async def reply(payload, timeout):
            header, catalog = payload.split(b"\n", 1)
            nonce, *fields = header.decode("ascii").split("\t")
            self.assertEqual(fields, [journal.PROJECT, VISIT, OBSERVATORY, "body", NONCE, PHOTO_PAWN, "-", SESSION])
            self.assertEqual(catalog, body)
            return projected(QUESTS[0], nonce=nonce)

        bridge = runtime.Bridge(Path("unused"), None)
        bridge.local_bridge = SimpleNamespace(command=AsyncMock(side_effect=reply))
        response = await bridge.command(journal.PROJECT, VISIT, OBSERVATORY, "body", NONCE, PHOTO_PAWN, "-", SESSION,
                                        catalog_body=body)
        self.assertEqual(response[journal.KEY]["rows"], {"Jmr_CrossRoads": [1, 3]})
        with self.assertRaisesRegex(ValueError, "Invalid native quest journal command"):
            await bridge.command(journal.PROJECT, VISIT, OBSERVATORY, "different-marker", NONCE, PHOTO_PAWN, "-", SESSION,
                                 catalog_body=body)
        with self.assertRaisesRegex(ValueError, "Invalid native quest journal command"):
            await bridge.command(journal.PROJECT, VISIT, OBSERVATORY, "Jmr_CrossRoads|1|3")
        bridge.local_bridge.command.assert_awaited_once()

    async def test_guest_applies_once_per_current_visit_and_ignores_stale_host_frame(self):
        frame = {"map": OBSERVATORY, "epoch": VISIT, "rows": {"Jmr_CrossRoads": [1, 3]}}
        scope = Mock(return_value=(NONCE, VISIT, OBSERVATORY, "a" * 32))
        client = SimpleNamespace(stock_interaction_scope=scope, last_game={"save_scope": NONCE}, gameplay_seen=10.,
                                 gameplay={"host_world": {journal.KEY: frame}},
                                 bridge=Mock(command=AsyncMock()), control=Mock())
        view = journal.GuestView()

        with patch.object(journal.time, "monotonic", return_value=10.1):
            await view.refresh(client)
            await view.refresh(client)
            scope.return_value = NONCE, NEXT_VISIT, OBSERVATORY, "a" * 32
            await view.refresh(client)
            self.assertEqual(client.bridge.command.await_count, 1)
            client.bridge.command.assert_awaited_with(journal.PROJECT, VISIT, OBSERVATORY, "Jmr_CrossRoads|1|3", NONCE,
                                                      "a" * 32, "-", NONCE, timeout=1, skip_if_busy=True)

            frame["epoch"] = NEXT_VISIT
            await view.refresh(client)
            self.assertEqual(client.bridge.command.await_count, 2)
            client.bridge.command.assert_awaited_with(journal.PROJECT, NEXT_VISIT, OBSERVATORY,
                                                      "Jmr_CrossRoads|1|3", NONCE, "a" * 32, "-", NONCE,
                                                      timeout=1, skip_if_busy=True)

    def test_narrative_page_validates_scope_and_preserves_stock_sections(self):
        code = "#Contact;Contact;Meet at the relay%2C by sign %40A%0Aren%C3%A9"
        page = (journal.NOTE_ROW, code)
        host = journal.parse_reply(captured(*QUESTS, page), (NONCE, journal.CAPTURE, OBSERVATORY))[journal.KEY]
        payload = journal._encode(host["rows"], notes=host["notes"])
        fields = (NONCE, journal.PROJECT, VISIT, OBSERVATORY, payload)
        self.assertEqual(journal.parse_reply(projected(*QUESTS, page), fields)[journal.KEY]["notes"], [code])
        with self.assertRaises(RuntimeError):
            journal.parse_reply(projected(*QUESTS, status="partial"), fields)
        with self.assertRaises(RuntimeError):
            journal.parse_reply(captured(page, (journal.NOTE_ROW, "#~")), (NONCE, journal.CAPTURE, OBSERVATORY))

        raw = lambda note: "\t".join((journal.DIALOGUE, *PHOTO_SCOPE, "12", "!note|" + note)).encode()
        long_note = code + "x" * 1700
        record = journal.parse_dialogue_input(raw(long_note))
        self.assertTrue(record.journal_note)
        self.assertEqual(record.target, f"{SESSION}@{VISIT}@12@!note|{long_note}")
        for malformed in (code.replace("%40", "@"), code.replace("%40", "%00"), code.replace("%40", "%41"),
                          code.replace("%C3%A9", "%FF"), code.replace("%2C", "%2c"), "#Missing;section",
                          "#~", code + "x" * journal.MAX_NOTE_BYTES):
            with self.subTest(malformed=malformed[:70]):
                self.assertIsNone(journal.parse_dialogue_input(raw(malformed)))

    def test_narrative_page_retries_an_unloaded_image_without_changing_its_text(self):
        plain = "#Contact;Contact;Meet at the relay"
        illustrated = plain + "^/FieldNotes/Textures/Relay.Relay"
        payload = journal._encode({}, notes=(illustrated,))
        fields = (NONCE, journal.PROJECT, VISIT, OBSERVATORY, payload)
        reply = journal.parse_reply(projected((journal.NOTE_ROW, plain), status="partial"), fields)
        self.assertTrue(reply[journal.KEY]["partial"])
        self.assertEqual(reply[journal.KEY]["notes"], [plain])
        reply = journal.parse_reply(projected((journal.NOTE_ROW, illustrated)), fields)
        self.assertEqual(reply[journal.KEY]["notes"], [illustrated])
        for invalid in ("#Contact;Contact;Different text", plain + "^/FieldNotes/Other.Other", ""):
            with self.subTest(invalid=invalid), self.assertRaisesRegex(RuntimeError, "partial readback"):
                rows = ((journal.NOTE_ROW, invalid),) if invalid else ()
                journal.parse_reply(projected(*rows, status="partial"), fields)
        for invalid in (plain + "^", illustrated + "^/FieldNotes/Other.Other", plain + "^../../Relay.Relay"):
            with self.subTest(invalid=invalid):
                self.assertFalse(journal._note(invalid))
        self.assertTrue(journal._note(plain + "%5ERelay"))

    def test_trigger_progress_uses_the_live_object_path_and_stock_transitions(self):
        actor = f"{OBSERVATORY}.Observitory_P:PersistentLevel.Quest_Trigger_BP_C_1"

        def report(path, quest, first, last, table=None):
            body = f"!step|{path}|{quest}|{first}|{last}"
            if table is not None:
                body += "|" + table
            return "\t".join((journal.DIALOGUE, *PHOTO_SCOPE, "12", body)).encode()

        result = journal.parse_dialogue_input(report(actor, "QPO_WallTape", 1, 2))
        self.assertEqual(result.target, f"{SESSION}@{VISIT}@12@!step|{actor}|QPO_WallTape|1|2")
        forced = journal.parse_dialogue_input(report(actor, "Raid_Refinery", 0, -7))
        self.assertEqual(forced.target, f"{SESSION}@{VISIT}@12@!step|{actor}|Raid_Refinery|0|-7")
        table = "/QuestMod/Tables/Contracts.Contracts"
        mounted = journal.parse_dialogue_input(report(actor, "MountedQuest", 0, -7, table))
        self.assertEqual(mounted.target, f"{SESSION}@{VISIT}@12@!step|{actor}|MountedQuest|0|-7|{table}")
        spawned = journal.parse_dialogue_input(report("-", "MountedQuest", 1, 2, table))
        self.assertEqual(spawned.target, f"{SESSION}@{VISIT}@12@!step|-|MountedQuest|1|2|{table}")
        for invalid in ("", "/QuestMod/Tables/Contracts", table + "|Extra"):
            self.assertIsNone(journal.parse_dialogue_input(report(actor, "MountedQuest", 0, -7, invalid)))
        for path, quest, first, last in (
            (actor.rsplit(":", 1)[0], "QPO_WallTape", 1, 2),
            (actor, "None", 1, 2),
            (actor, "QPO_WallTape", 0, 2),
            (actor, "Raid_Refinery", 0, -10),
            (actor, "Raid_Refinery", "00", -7),
            (actor, "QPO_WallTape", 2, 2),
            (actor, "QPO_WallTape", 1, -7),
            (actor, "QPO_WallTape", "01", 2),
            (actor, "QPO_WallTape", 1, 2**31),
            ("-", "MountedQuest", 0, -7),
            ("-", "MountedQuest", 2, 1),
        ):
            self.assertIsNone(journal.parse_dialogue_input(report(path, quest, first, last)))

    def test_spawned_trigger_rewards_bind_to_one_quest_outcome(self):
        def report(path, before, after, table, rewards):
            body = f"!step|{path}|MountedQuest|{before}|{after}|{table}|{rewards}"
            return journal.parse_dialogue_input("\t".join((journal.DIALOGUE, *PHOTO_SCOPE, "12", body)).encode())

        table = "/QuestMod/Tables/Contracts.Contracts"
        rewards = "3;2:9;2:5;r;Map_Ready:7"
        result = report("-", 0, -7, table, rewards)
        self.assertEqual(result.target, f"{SESSION}@{VISIT}@12@!step|-|MountedQuest|0|-7|{table}|{rewards}")
        self.assertIsNotNone(report("-", 0, -7, "", "0;-;-;m;-"))
        self.assertIsNotNone(report("-", 1, 2, "", "-;-;2:-5;a;Map_Ready:7"))
        self.assertIsNone(report("-", 1, 2, table, rewards))
        self.assertIsNone(report(f"{OBSERVATORY}.Observitory_P:PersistentLevel.Quest_Trigger_BP_C_1",
                                 0, -7, table, rewards))
        for malformed in ("-1;-;-;m;-", "-;-;-;m;-", "03;-;-;m;-", "3;2:1,2:1;-;m;-", "3;-;256:1;m;-",
                          "3;-;-;x;Map_Ready:7", "3;-;-;m;Player_Xp:7", "3;-;-;m;Map_Ready:7,map_ready:1",
                          "3;-;-;m;Map_Ready:7;extra", "3;-;-;m;"):
            with self.subTest(malformed=malformed):
                self.assertIsNone(report("-", 0, -7, table, malformed))

    def test_streamed_trigger_report_carries_its_condition_and_typed_rewards(self):
        actor = "/QuestMod/Maps/Annex.Annex:PersistentLevel.Quest_Trigger_BP_C_1"
        table = "/QuestMod/Tables/Contracts.Contracts"
        rewards = "-;2:9;2:5;a;Map_Ready:7"
        forced_rewards = "3;2:9;2:5;a;Map_Ready:7"

        def report(path, before, after, source, effects, required):
            body = f"!step|{path}|MountedQuest|{before}|{after}|{source}|{effects}|{required}"
            raw = "\t".join((journal.DIALOGUE, *PHOTO_SCOPE, "12", body)).encode()
            return journal.parse_dialogue_input(raw)

        expected = f"!step|{actor}|MountedQuest|1|2|{table}|{rewards}|-1"
        self.assertEqual(report(actor, 1, 2, table, rewards, -1).body, expected)
        self.assertIsNotNone(report(actor, 1, 2, "", "", 1))
        self.assertIsNotNone(report(actor, 0, -7, table, forced_rewards, 0))
        for invalid in (
            ("-", 1, 2, table, rewards, -1), (actor, 1, 2, table, rewards, 2),
            (actor, 1, 2, table, rewards, "01"), (actor, 1, 2, table, forced_rewards, -1),
            (actor, 0, -7, table, "", 0), (actor, 1, 2, "/QuestMod/Bad", rewards, -1),
            (actor.replace(":PersistentLevel.", "."), 1, 2, table, rewards, -1),
        ):
            with self.subTest(report=invalid):
                self.assertIsNone(report(*invalid))

    def test_scripted_aggression_reports_only_the_stock_trigger_identity(self):
        actor = f"{OBSERVATORY}.Observitory_P:PersistentLevel.NPC_AgroTrigger_BP_C_1"

        def report(target):
            return "\t".join((journal.DIALOGUE, *PHOTO_SCOPE, "12", f"!aggro|{target}")).encode()

        result = journal.parse_dialogue_input(report(actor))
        self.assertEqual(result.target, f"{SESSION}@{VISIT}@12@!aggro|{actor}")
        for target in (actor + "|Player", actor.rsplit(":", 1)[0], f"{actor}@1"):
            self.assertIsNone(journal.parse_dialogue_input(report(target)))

    def test_tracked_quest_round_trips_with_its_counter_including_zero_and_absence(self):
        quest, flag = "Sab_Fuel_01", "Kill_ForestTank"
        for step, value in ((0, "0"), (6, "6"), (1, "-")):
            with self.subTest(step=step, value=value):
                row = (journal.ROW, quest, str(step), "7", "!" + flag)
                counter = (journal.FLAG_ROW, flag, value)
                frame = journal.parse_reply(captured(row, counter), (NONCE, journal.CAPTURE, OBSERVATORY))[journal.KEY]
                self.assertEqual(frame["trackers"], {quest: flag})
                payload = journal._encode(frame["rows"], flags=frame["flags"], trackers=frame["trackers"])
                self.assertEqual(payload, f"{quest}|{step}|7|!{flag},!{flag}|{value}")
                fields = (NONCE, journal.PROJECT, VISIT, OBSERVATORY, payload)
                projected_frame = journal.parse_reply(projected(row, counter), fields)[journal.KEY]
                self.assertEqual(projected_frame["trackers"], frame["trackers"])
                self.assertEqual(projected_frame["flags"], frame["flags"])
        active = (journal.ROW, quest, "1", "7", "!" + flag)
        retired = (journal.ROW, quest, "-10", "7", "!" + flag)
        for records in ((active,), (active, (journal.FLAG_ROW, flag, "2")),
                        (retired, (journal.FLAG_ROW, flag, "1"))):
            with self.assertRaisesRegex(RuntimeError, "invalid quest tracker"):
                journal.parse_reply(captured(*records), (NONCE, journal.CAPTURE, OBSERVATORY))

    async def test_note_submission_waits_for_the_host_snapshot_that_contains_the_write(self):
        view = journal.GuestView()
        frame = {"map": OBSERVATORY, "epoch": VISIT, "rows": {}, "note_revision": 1}
        scope = Mock(return_value=(SESSION, VISIT, OBSERVATORY, "a" * 32))
        client = SimpleNamespace(stock_interaction_scope=scope, last_game={"save_scope": NONCE}, gameplay_seen=10.,
                                 gameplay={"host_world": {journal.KEY: frame}},
                                 bridge=Mock(command=AsyncMock()), control=Mock())
        with patch.object(journal.time, "monotonic", return_value=10.1):
            view.expect_note(client, 2)
            await view.refresh(client)
            client.bridge.command.assert_not_awaited()
            page = "#Relay Notes;Relay Notes;New message"
            frame.update(notes=[page], note_revision=2)
            await view.refresh(client)
            client.bridge.command.assert_awaited_once_with(journal.PROJECT, VISIT, OBSERVATORY, page, NONCE, "a" * 32,
                                                           "-", SESSION, timeout=1, skip_if_busy=True)
            await view.refresh(client)
            self.assertEqual(client.bridge.command.await_count, 1)

            view.expect_note(client, 3)
            client.stock_join_generation = 1
            await view.refresh(client)
            self.assertEqual(client.bridge.command.await_count, 1)
            frame["note_revision"] = 3
            await view.refresh(client)
            self.assertEqual(client.bridge.command.await_count, 2)
            self.assertEqual(client.bridge.command.await_args_list[0], client.bridge.command.await_args_list[1])
            await view.refresh(client)
            self.assertEqual(client.bridge.command.await_count, 2)

    async def test_replacement_save_can_project_before_previous_save_note_arrives(self):
        view = journal.GuestView()
        frame = {"map": OBSERVATORY, "epoch": VISIT, "rows": {}}
        client = SimpleNamespace(stock_interaction_scope=lambda: (SESSION, VISIT, OBSERVATORY, PHOTO_PAWN),
                                 last_game={"save_scope": NONCE}, gameplay_seen=10.,
                                 gameplay={"host_world": {journal.KEY: frame}},
                                 bridge=Mock(command=AsyncMock()), control=Mock())
        payload = "Jmr_CrossRoads|1|3"
        with patch.object(journal.time, "monotonic", return_value=10.1):
            view.expect_note(client, 2)
            await view.refresh(client)
            client.bridge.command.assert_not_awaited()
            frame.update(rows={"Jmr_CrossRoads": [1, 3]})
            client.last_game = {"save_scope": "b" * 32}
            await view.refresh(client)
            client.bridge.command.assert_awaited_once_with(journal.PROJECT, VISIT, OBSERVATORY, payload, "b" * 32, PHOTO_PAWN,
                                                           "-", SESSION, timeout=1, skip_if_busy=True)

    async def test_activation_receipts_reconcile_only_after_the_matching_host_snapshot(self):
        view = journal.GuestView()
        frame = {"map": OBSERVATORY, "epoch": VISIT, "rows": {}, "activation_revision": 2}
        client = SimpleNamespace(stock_interaction_scope=lambda: (SESSION, VISIT, OBSERVATORY, PHOTO_PAWN),
                                 last_game={"save_scope": NONCE}, gameplay_seen=10.,
                                 gameplay={"host_world": {journal.KEY: frame}}, bridge=Mock(command=AsyncMock()),
                                 control=Mock())
        with patch.object(journal.time, "monotonic", return_value=10.1):
            await view.refresh(client)
            view.settle_activation(client, 7, 3)
            await view.refresh(client)
            self.assertEqual(client.bridge.command.await_count, 1)

            view.settle_activation(client, 9, 0)
            await view.refresh(client)
            client.bridge.command.assert_awaited_with(journal.PROJECT, VISIT, OBSERVATORY, "-", NONCE, PHOTO_PAWN,
                                                       "9", SESSION, timeout=1, skip_if_busy=False)
            self.assertEqual(view.activation_receipts, {7: 3})

            async def replace_connection(*args, **kwargs):
                client.stock_join_generation = 1
                return {}

            frame["activation_revision"] = 3
            client.bridge.command.side_effect = replace_connection
            await view.refresh(client)
            self.assertEqual(view.activation_receipts, {7: 3})
            client.bridge.command.side_effect = None
            await view.refresh(client)
            client.bridge.command.assert_awaited_with(journal.PROJECT, VISIT, OBSERVATORY, "-", NONCE, PHOTO_PAWN,
                                                       "7", SESSION, timeout=1, skip_if_busy=False)
            await view.refresh(client)
            self.assertEqual(client.bridge.command.await_count, 4)
            self.assertFalse(view.activation_receipts)

    def test_photo_needs_an_exact_scoped_actor_and_objective(self):
        fields = (journal.PHOTO, *PHOTO_SCOPE, "7", PHOTO_BODY)
        self.assertEqual(journal.parse_photo_input("\t".join(fields).encode("ascii")),
                         journal.PhotoInput(PHOTO_SCOPE, 7, PHOTO_BODY))
        self.assertIsNone(journal.parse_photo_input(PHOTO_BODY.encode("ascii")))
        for index, replacement in (
            (1, "0" * 32), (2, ""), (3, CHARACTER), (4, CROSSROADS),
            (5, "Player_FP_C Missing"), (6, "0"), (6, str(2**53)),
            (7, "MissingActor|CameraTarget_BP|Photo_BrnzQuarry"),
            (7, PHOTO_BODY.replace("CameraTarget_BP", "Other.Component")),
            (7, PHOTO_BODY.replace("Photo_BrnzQuarry", "Photo/BrnzQuarry")),
        ):
            with self.subTest(index=index, value=replacement):
                invalid = (*fields[:index], replacement, *fields[index + 1:])
                self.assertIsNone(journal.parse_photo_input("\t".join(invalid).encode("ascii")))

    def test_photo_reply_covers_the_exact_request_and_known_outcome(self):
        fields = (NONCE, journal.PHOTO, PHOTO_MAP, NEXT_VISIT, *PHOTO_SOURCE, *PHOTO_BINDING)
        reply = (journal.PHOTO + "-reply", "1", fields[0], *fields[2:], "applied")
        self.assertEqual(journal.parse_photo_reply(wire(reply), fields), {journal.PHOTO_RESULT: "applied"})
        for index, wrong in ((2, VISIT), (3, CROSSROADS), (4, VISIT), (5, PHOTO_SOURCE[0] + "_2"),
                             (6, "CameraTarget_BP_2"), (7, "Photo_Other"), (8, str(PHOTO_NATIVE_VISIT + 1)),
                             (9, "a" * 32), (10, PHOTO_PAWN + "3")):
            with self.subTest(index=index), self.assertRaisesRegex(RuntimeError, "match its request"):
                journal.parse_photo_reply(wire((*reply[:index], wrong, *reply[index + 1:])), fields)
        with self.assertRaisesRegex(RuntimeError, "unknown outcome"):
            journal.parse_photo_reply(wire((*reply[:-1], "accepted")), fields)

    def test_photo_input_and_receipt_bind_the_authored_table(self):
        actor, component, _ = PHOTO_SOURCE
        quest = "MountedCameraQuest"
        table = "/CustomCampaign/Quests/Photography.Photography"
        reference = f"{quest}#{table}"
        target = f"{actor}|{component}|{reference}"
        fields = (journal.PHOTO, *PHOTO_SCOPE, "7")
        self.assertEqual(journal.parse_photo_input(wire((*fields, target)).removesuffix("\n").encode("ascii")),
                         journal.PhotoInput(PHOTO_SCOPE, 7, target))
        for invalid in (f"{quest}#", f"{quest}#{table}#extra", f"{quest}#Photography.Photography",
                        f"{quest}#{table}.Other", f"{quest}#/{'x' * 181}/Photo.Photo"):
            with self.subTest(reference=invalid):
                wrong = "\t".join((*fields, f"{actor}|{component}|{invalid}")).encode("ascii")
                self.assertIsNone(journal.parse_photo_input(wrong))

        command = (NONCE, journal.PHOTO, PHOTO_MAP, NEXT_VISIT, actor, component, reference, *PHOTO_BINDING)
        reply = (journal.PHOTO + "-reply", "1", NONCE, *command[2:], "applied")
        self.assertEqual(journal.parse_photo_reply(wire(reply), command), {journal.PHOTO_RESULT: "applied"})
        for other in (quest, reference.replace(".Photography", ".OtherTable")):
            with self.subTest(reference=other), self.assertRaisesRegex(RuntimeError, "match its request"):
                journal.parse_photo_reply(wire((*reply[:7], other, *reply[8:])), command)

    def test_streamed_photo_keeps_the_exact_recipe_in_its_receipt(self):
        actor, component, quest = PHOTO_SOURCE
        reference = f"{quest}#/CustomCampaign/Quests/Photography.Photography"
        report = "1,1,1,1,a;DiscoveredSite:1;SurveyCredit:2"
        input_fields = (journal.PHOTO, *PHOTO_SCOPE, "7")

        def read(claim):
            body = f"{actor}|{component}|{claim}"
            return journal.parse_photo_input(wire((*input_fields, body)).removesuffix("\n").encode("ascii"))

        claim = f"{reference};{report}"
        record = read(claim)
        self.assertEqual(record, journal.PhotoInput(PHOTO_SCOPE, 7, f"{actor}|{component}|{claim}"))
        command = (NONCE, journal.PHOTO, PHOTO_MAP, NEXT_VISIT, actor, component, claim, *PHOTO_BINDING)
        receipt = (journal.PHOTO + "-reply", "1", NONCE, *command[2:], "already-applied")
        self.assertEqual(journal.parse_photo_reply(wire(receipt), command), {journal.PHOTO_RESULT: "already-applied"})
        with self.assertRaisesRegex(RuntimeError, "match its request"):
            journal.parse_photo_reply(wire((*receipt[:7], reference, *receipt[8:])), command)

        for malformed in (
            "1,1,2,1,a;DiscoveredSite:1;SurveyCredit:2",
            "1,-1,1,1,a;DiscoveredSite:1;SurveyCredit:2",
            "1,1,1,1,a;-;SurveyCredit:1,surveycredit:2",
            "1,1,1,1,a;-;SurveyCredit:2147483648",
            "1,1,1,1,a;-;SilverfishCoop_Photo_Once:1",
            "1,1,1,1,a;-;SurveyCredit:2;extra",
        ):
            with self.subTest(report=malformed):
                self.assertIsNone(read(f"{reference};{malformed}"))

        self.assertIsNotNone(read("!flags;0,0,0,0,m;-;SurveyCredit:2"))
        self.assertIsNone(read("!flags;0,0,0,1,m;-;SurveyCredit:2"))
        self.assertIsNone(read("!flags;0,0,0,0,m;-;-"))

    def test_flag_only_photo_binds_the_actor_without_a_quest_reference(self):
        actor, component, _ = PHOTO_SOURCE
        target = f"{actor}|{component}|!flags"
        fields = (journal.PHOTO, *PHOTO_SCOPE, "7")
        self.assertEqual(journal.parse_photo_input("\t".join((*fields, target)).encode("ascii")),
                         journal.PhotoInput(PHOTO_SCOPE, 7, target))
        for suffix in ("|Reward", "#/CustomCampaign/Quests/Photography.Photography"):
            with self.subTest(suffix=suffix):
                self.assertIsNone(journal.parse_photo_input("\t".join((*fields, target + suffix)).encode("ascii")))

        command = (NONCE, journal.PHOTO, PHOTO_MAP, NEXT_VISIT, actor, component, "!flags", *PHOTO_BINDING)
        reply = (journal.PHOTO + "-reply", "1", NONCE, *command[2:], "applied")
        self.assertEqual(journal.parse_photo_reply(wire(reply), command), {journal.PHOTO_RESULT: "applied"})
        with self.assertRaisesRegex(RuntimeError, "match its request"):
            journal.parse_photo_reply(wire((*reply[:7], PHOTO_SOURCE[2], *reply[8:])), command)

    def test_dialogue_input_and_receipt_bind_the_exact_quest_table_and_visit(self):
        # A short export can still fit in the full path budget when the package leaf is long.
        root = "/Custom-Campaign/"
        package_leaf = "x" * (journal.TABLE_OBJECT_PATH_LIMIT - len(root) - len(".Harbor-Quests"))
        table = f"{root}{package_leaf}.Harbor-Quests"
        activation = f"CustomContact|{table}|1"
        fields = (journal.DIALOGUE, *PHOTO_SCOPE, "7", activation)
        record = journal.DialogueInput(PHOTO_SCOPE, 7, activation)
        self.assertEqual(journal.parse_dialogue_input("\t".join(fields).encode()), record)
        for wrong in ("invalid/" + activation, activation.replace(".Harbor-Quests", ""),
                      activation.replace(table, table + "x"), activation.replace(".Harbor-Quests", "..Harbor-Quests"),
                      activation.replace(root, "/../"), activation.replace(root, "//Custom-Campaign/"),
                      activation[:-1] + "01", activation[:-1] + "0", activation + "|surplus"):
            with self.subTest(wrong=wrong):
                self.assertIsNone(journal.parse_dialogue_input("\t".join((*fields[:-1], wrong)).encode()))
        command = (NONCE, journal.DIALOGUE, PHOTO_MAP, record.operation(UUID(CHARACTER)), activation, *PHOTO_BINDING)
        reply = (journal.DIALOGUE + "-reply", "1", NONCE, *command[2:], "applied")
        self.assertEqual(journal.parse_dialogue_reply(wire(reply), command), {journal.DIALOGUE_RESULT: "applied"})
        for index, wrong in ((3, CROSSROADS), (5, activation[:-1] + "2"), (6, "18")):
            with self.subTest(index=index), self.assertRaisesRegex(RuntimeError, "match its request"):
                journal.parse_dialogue_reply(wire((*reply[:index], wrong, *reply[index + 1:])), command)

    async def test_dialogue_relays_an_observed_activation_only_for_the_current_guest(self):
        host = self.photo_host()
        bridge = SimpleNamespace(local_bridge=object(), command=AsyncMock(return_value={journal.DIALOGUE_RESULT: "applied"}))
        view = journal.HostView()
        view.next_capture = 42.
        activation = "CustomContact|/CustomCampaign/Quests/SharedQuests.SharedQuests|1"
        record = journal.DialogueInput(PHOTO_SCOPE, 7, activation)
        operation = record.operation(UUID(CHARACTER))
        with patch.object(journal.time, "monotonic", return_value=20.1):
            with self.assertRaisesRegex(party.RuleError, "stock_dialogue_scope_unavailable"):
                await view.record_dialogue(host, bridge, "unauthorized", CHARACTER, operation, record.target)
            bridge.command.assert_not_awaited()
            result = await view.record_dialogue(host, bridge, "photographer", CHARACTER, operation, record.target)
        self.assertTrue(record.verifies(result[journal.DIALOGUE_RESULT], CHARACTER, operation))
        bridge.command.assert_awaited_once_with(journal.DIALOGUE, PHOTO_MAP, operation, activation, *PHOTO_BINDING,
                                                timeout=2, update_status=False)
        self.assertEqual(view.next_capture, 0.)

    async def test_dialogue_replay_keeps_the_original_receipt_and_journal_revision(self):
        view = journal.HostView()
        host = self.photo_host()
        bridge = SimpleNamespace(local_bridge=object(), command=AsyncMock(return_value={journal.DIALOGUE_RESULT: "applied"}))
        records = (
            (journal.DialogueInput(PHOTO_SCOPE, 7, "CustomContact|/CustomCampaign/Quests/Shared.Shared|1"),
             "activation_revision"),
            (journal.DialogueInput(PHOTO_SCOPE, 8, "!note|#Contact;Dispatch;Meet at the relay"), "note_revision"),
        )
        with patch.object(journal.time, "monotonic", return_value=20.1):
            for index, (record, revision) in enumerate(records, start=1):
                with self.subTest(revision=revision):
                    operation = record.operation(UUID(CHARACTER))
                    first = await view.record_dialogue(host, bridge, "photographer", CHARACTER, operation, record.target)
                    self.assertEqual(first[journal.DIALOGUE_RESULT][revision], 1)
                    view.next_capture = 21.

                    # The peer can recover the same character with a replacement pawn.
                    host.native_recipients = lambda: {CHARACTER: {"connected": True, "pawn": "replacement pawn"}}
                    repeated = await view.record_dialogue(host, bridge, "photographer", CHARACTER, operation, record.target)
                    self.assertEqual(repeated, first)
                    self.assertEqual(view.next_capture, 21.)
                    self.assertEqual(bridge.command.await_count, index)

                    changed = journal.DialogueInput(PHOTO_SCOPE, record.sequence + 20, record.body)
                    with self.assertRaisesRegex(party.RuleError, "operation_id_conflict"):
                        await view.record_dialogue(host, bridge, "photographer", CHARACTER, operation, changed.target)
                    with self.assertRaisesRegex(party.RuleError, "stock_dialogue_scope_unavailable"):
                        await view.record_dialogue(host, bridge, "unqualified", CHARACTER, operation, record.target)
                    self.assertEqual(bridge.command.await_count, index)

    async def test_guest_retries_quest_reports_until_the_same_host_visit_is_ready(self):
        actor = f"{PHOTO_LEVEL}.Quest_Trigger_BP_C_1"
        step = journal.DialogueInput(PHOTO_SCOPE, 7, f"!step|{actor}|Jmr_CrossRoads|1|2")
        photo = journal.PhotoInput(PHOTO_SCOPE, 8, PHOTO_BODY)
        for record, refusal, method in (
            (step, "stock_dialogue_scope_unavailable", "record_dialogue"),
            (photo, "stock_photo_scope_unavailable", "record_photo"),
        ):
            with self.subTest(action=record.action):
                relay = layout.GuestPersonalActions()
                self.addAsyncCleanup(relay.close)
                host = self.photo_host()
                host.last_seen = journal.time.monotonic()
                host.last_game.pop(journal.PHOTO_VISIT)
                dispatch = getattr(journal.HostView(), method)
                host_bridge = SimpleNamespace(local_bridge=object(), command=AsyncMock(side_effect=[
                    {record.result_key: refusal}, {record.result_key: "applied"},
                ]))

                async def deliver(action, operation, target):
                    self.assertEqual(action, record.action)
                    return await dispatch(host, host_bridge, "photographer", CHARACTER, operation, target)

                inputs = iter([[record]])
                client = SimpleNamespace(
                    last_game={"native_resident_guest_status": True, "save_scope": PHOTO_SCOPE[2]},
                    stock_interaction_scope=lambda: (SESSION, VISIT, PHOTO_MAP, PHOTO_PAWN),
                    invite={"character_id": CHARACTER},
                    control=Mock(),
                    stock_quest_journal=SimpleNamespace(applied=True),
                    bridge=SimpleNamespace(local_bridge=object(), input_namespace=UUID(CHARACTER),
                                           resident_personal_inputs=lambda **_: next(inputs, []),
                                           wake_guest_update=Mock()),
                    gameplay_action=AsyncMock(side_effect=deliver),
                )
                self.assertTrue(await relay.poll(client, True))
                self.assertTrue(await relay.task)
                host_bridge.command.assert_not_awaited()
                host.last_game[journal.PHOTO_VISIT] = PHOTO_NATIVE_VISIT
                self.assertTrue(await relay.poll(client, True))
                relay._attempt(record).retry_at = 0.
                self.assertTrue(await relay.poll(client, True))
                self.assertTrue(await relay.task)
                self.assertEqual(host_bridge.command.await_count, 1)
                self.assertTrue(await relay.poll(client, True))
                relay._attempt(record).retry_at = 0.
                self.assertTrue(await relay.poll(client, True))
                self.assertFalse(await relay.task)
                self.assertFalse(await relay.poll(client, True))
                expected = call(record.action, record.operation(UUID(CHARACTER)), record.target)
                self.assertEqual(client.gameplay_action.await_args_list, [expected] * 3)
                self.assertEqual(host_bridge.command.await_args_list, [host_bridge.command.await_args] * 2)
                self.assertTrue(client.stock_quest_journal.applied)

    async def test_missing_mounted_dialogue_table_retries_the_same_activation_then_settles(self):
        pending = "stock_dialogue_template_pending"
        record = journal.DialogueInput(PHOTO_SCOPE, 7, "CustomContact|/CustomCampaign/Quests/Shared.Shared|1")
        for outcomes, revision in (((pending, pending, "applied"), 1), ((pending, pending, pending), 0),
                                   (("stock_dialogue_template_unavailable",), 0)):
            with self.subTest(outcomes=outcomes):
                relay = layout.GuestPersonalActions()
                self.addAsyncCleanup(relay.close)
                host = self.photo_host()
                host.last_seen = journal.time.monotonic()
                view = journal.HostView()
                host_bridge = SimpleNamespace(local_bridge=object(), command=AsyncMock(
                    side_effect=[{record.result_key: outcome} for outcome in outcomes]))

                async def deliver(action, operation, target):
                    self.assertEqual(action, record.action)
                    return await view.record_dialogue(host, host_bridge, "photographer", CHARACTER, operation, target)

                inputs = iter([[record]])
                client = SimpleNamespace(
                    last_game={"native_resident_guest_status": True, "save_scope": PHOTO_SCOPE[2]},
                    stock_interaction_scope=lambda: (SESSION, VISIT, PHOTO_MAP, PHOTO_PAWN),
                    invite={"character_id": CHARACTER}, control=Mock(),
                    stock_quest_journal=SimpleNamespace(applied=True, settle_activation=Mock()),
                    bridge=SimpleNamespace(local_bridge=object(), input_namespace=UUID(CHARACTER),
                                           resident_personal_inputs=lambda **_: next(inputs, []),
                                           wake_guest_update=Mock()),
                    gameplay_action=AsyncMock(side_effect=deliver),
                )
                for index, outcome in enumerate(outcomes, start=1):
                    relay._attempt(record).retry_at = 0.
                    self.assertTrue(await relay.poll(client, True))
                    retry = index < len(outcomes)
                    self.assertIs(await relay.task, retry)
                    if retry:
                        self.assertTrue(client.stock_quest_journal.applied)
                        client.stock_quest_journal.settle_activation.assert_not_called()
                        self.assertEqual(view.activation_revision, 0)
                        self.assertTrue(await relay.poll(client, True))

                self.assertFalse(await relay.poll(client, True))
                self.assertNotIn(record, relay._attempts)
                operation = record.operation(UUID(CHARACTER))
                expected = call(journal.DIALOGUE, PHOTO_MAP, operation, record.body, *PHOTO_BINDING,
                                timeout=2, update_status=False)
                self.assertEqual(host_bridge.command.await_args_list, [expected] * len(outcomes))
                self.assertEqual(view.activation_revision, revision)
                client.stock_quest_journal.settle_activation.assert_called_once_with(
                    client, record.sequence, revision)

    async def test_waiting_for_a_quest_table_releases_inventory_but_keeps_quest_order(self):
        table = "/CustomCampaign/Quests/Shared.Shared"
        room = "/CustomCampaign/Maps/Room.Room:PersistentLevel"
        for blocked in (
            journal.DialogueInput(PHOTO_SCOPE, 7, f"CustomContact|{table}|1"),
            journal.DialogueInput(PHOTO_SCOPE, 7, f"!step|{room}.Quest_Trigger_BP_C_1|CustomContact|1|2|{table}||1"),
            journal.PhotoInput(PHOTO_SCOPE, 7, f"{room}.StaticMeshActor_1|CameraTarget_BP|CustomContact#{table};1,1,1,1,m;-;-"),
        ):
            with self.subTest(blocked=blocked):
                await self.check_quest_template_wait_keeps_order(blocked)

    async def check_quest_template_wait_keeps_order(self, blocked):
        relay = layout.GuestPersonalActions()
        self.addAsyncCleanup(relay.close)
        photo = journal.PhotoInput(PHOTO_SCOPE, 8, PHOTO_BODY)
        edit = layout.LayoutInput(PHOTO_SCOPE, 1, "0:-:0123456789ABCDEF0123456789ABCDEF")
        records = iter(([blocked, photo], [edit]))
        namespace = UUID(CHARACTER)
        requests = []
        template_available = False
        inventory_available = False

        async def deliver(action, operation, target):
            record = next(record for record in (blocked, photo, edit) if record.operation(namespace) == operation)
            self.assertEqual((action, target), (record.action, record.target))
            requests.append(record)
            if record is blocked and not template_available:
                raise party.RuleError("stock_photo_template_pending" if record.action == journal.PHOTO
                                      else "stock_dialogue_template_pending")
            if record is edit and not inventory_available:
                raise party.RuleError("game_snapshot_unavailable")
            return {record.result_key: {
                "session": SESSION, "visit": VISIT, "map": PHOTO_MAP, "character": CHARACTER, "sequence": record.sequence,
                record.body_key: record.body, "operation_id": operation, "status": "applied", "activation_revision": 1,
            }}

        client = SimpleNamespace(
            last_game={"native_resident_guest_status": True, "save_scope": PHOTO_SCOPE[2]},
            stock_interaction_scope=lambda: (SESSION, VISIT, PHOTO_MAP, PHOTO_PAWN),
            invite={"character_id": CHARACTER}, control=Mock(),
            stock_quest_journal=SimpleNamespace(applied=True, settle_activation=Mock()),
            bridge=SimpleNamespace(local_bridge=object(), input_namespace=namespace,
                                   resident_personal_inputs=lambda **_: next(records, []), wake_guest_update=Mock()),
            gameplay_action=AsyncMock(side_effect=deliver),
        )
        clock = Mock(return_value=50.)
        with patch.object(layout, "time", SimpleNamespace(monotonic=clock)):
            self.assertTrue(await relay.poll(client, True))
            self.assertTrue(await relay.task)
            self.assertFalse(relay.inventory_pending)
            self.assertTrue(await relay.poll(client, True))
            self.assertIsNotNone(relay.task, "The inventory edit should run while the quest waits for its table")
            self.assertTrue(await relay.task)
            await relay.poll(client, True)
            self.assertEqual(requests, [blocked, edit])
            self.assertTrue(relay.inventory_pending)

            template_available = inventory_available = True
            clock.return_value = 51.
            await relay.poll(client, True)
            self.assertFalse(await relay.task)
            await relay.poll(client, True)
            self.assertFalse(await relay.task)
            await relay.poll(client, True)
            self.assertFalse(await relay.task)
            self.assertFalse(await relay.poll(client, True))
            self.assertEqual(requests, [blocked, edit, edit, blocked, photo])
            self.assertFalse(relay.inventory_pending)
            if blocked.quest_activation:
                client.stock_quest_journal.settle_activation.assert_called_once_with(client, blocked.sequence, 1)
            else:
                client.stock_quest_journal.settle_activation.assert_not_called()

    async def test_dialogue_turnin_keeps_the_selection_and_visit_through_stock_settlement(self):
        speaker = f"NPC_Guide_C {PHOTO_LEVEL}.NPC_Guide_C_1"
        selection = f"{speaker}|ModQuest"
        record = journal.DialogueTurnIn(PHOTO_SCOPE, 4, selection)
        self.assertEqual(journal.parse_dialogue_turnin_input(
            "\t".join((record.action, *record.scope, str(record.sequence), record.body)).encode()), record)
        self.assertIsNone(journal.dialogue_turnin_selection(f"{speaker}|ModQuest|Extra"))
        self.assertIsNone(journal.dialogue_turnin_selection(f"{speaker.replace(' ', '')}|ModQuest"))
        host = self.photo_host()
        host.stock_quest_journal = journal.HostView()
        host.stock_quest_journal.next_capture = 42.
        bridge = SimpleNamespace(local_bridge=object())
        operation = record.operation(UUID(CHARACTER))
        with patch.object(board, "perform", new_callable=AsyncMock,
                          return_value={"effect": "native_quest_changed", "step": board.COMPLETE}) as settle:
            with self.assertRaisesRegex(party.RuleError, "native_board_contract_unavailable"):
                await board.dialogue_turnin(host, bridge, "unauthorized", CHARACTER, operation, record.target)
            settle.assert_not_awaited()
            result = await board.dialogue_turnin(host, bridge, "photographer", CHARACTER, operation, record.target)
            settle.assert_awaited_once_with(host, bridge, CHARACTER, "turnin", "ModQuest", board=speaker,
                                           visit=VISIT, command=board.DIALOGUE_COMMAND, operation=operation,
                                           fingerprint=[board.DIALOGUE_COMMAND, record.target])
        self.assertTrue(record.verifies(result[journal.DIALOGUE_TURNIN_RESULT], CHARACTER, operation))
        self.assertEqual(host.stock_quest_journal.next_capture, 0.)

    @staticmethod
    def photo_host():
        return SimpleNamespace(
            last_game={"state": "hosting", "map": PHOTO_MAP, journal.PHOTO_VISIT: PHOTO_NATIVE_VISIT},
            zone_epoch=VISIT, last_seen=20.,
            transitioning=False, stopping=False, native_checkpoint_unsafe=False, resident_native_host=True, party={},
            control=SimpleNamespace(generation=SESSION),
            authenticated_guest=lambda guest_id: ("guest", CHARACTER) if guest_id == "photographer" else None,
            native_recipients=lambda: {CHARACTER: {"connected": True, "pawn": PHOTO_PAWN}},
        )

    async def test_stale_unauthorized_or_unscoped_photo_never_dispatches(self):
        host = self.photo_host()
        bridge = SimpleNamespace(local_bridge=object(), command=AsyncMock())
        view = journal.HostView()
        live = journal.PhotoInput(PHOTO_SCOPE, 7, PHOTO_BODY).target
        stale = journal.PhotoInput((SESSION, NEXT_VISIT, *PHOTO_SCOPE[2:]), 7, PHOTO_BODY).target
        with patch.object(journal.time, "monotonic", return_value=20.1):
            for guest, target, error in (
                ("photographer", PHOTO_BODY, "invalid_target"),
                ("photographer", stale, "owner_unavailable"),
                ("unauthorized", live, "owner_unavailable"),
            ):
                with self.subTest(guest=guest, target=target), self.assertRaisesRegex(party.RuleError, error):
                    await view.record_photo(host, bridge, guest, CHARACTER, NONCE, target)
            host.last_game.pop(journal.PHOTO_VISIT)
            with self.assertRaisesRegex(party.RuleError, "owner_unavailable"):
                await view.record_photo(host, bridge, "photographer", CHARACTER, NONCE, live)
        bridge.command.assert_not_awaited()

    async def test_photo_retry_preserves_operation_and_accepts_native_duplicate_receipt(self):
        host = self.photo_host()
        request = journal.PhotoInput(PHOTO_SCOPE, 7, PHOTO_BODY)
        operation = request.operation(UUID(CHARACTER))
        outcomes = iter(("applied", "already-applied"))

        async def reply(action, *args, **_):
            fields = (NONCE, action, *args)
            return journal.parse_photo_reply(wire((journal.PHOTO + "-reply", "1", NONCE,
                                                  *args, next(outcomes))), fields)

        bridge = SimpleNamespace(local_bridge=object(), command=AsyncMock(side_effect=reply))
        view = journal.HostView()
        view.next_capture = 21.
        with patch.object(journal.time, "monotonic", return_value=20.1):
            first = await view.record_photo(host, bridge, "photographer", CHARACTER, operation, request.target)
            replay = await view.record_photo(host, bridge, "photographer", CHARACTER, operation, request.target)
        first, replay = first[journal.PHOTO_RESULT], replay[journal.PHOTO_RESULT]
        self.assertTrue(request.verifies(first, CHARACTER, operation))
        self.assertTrue(request.verifies(replay, CHARACTER, operation))
        self.assertEqual(first, {**replay, "status": "applied"})
        self.assertEqual(replay["status"], "already-applied")
        sent = call(journal.PHOTO, PHOTO_MAP, operation, *PHOTO_SOURCE, *PHOTO_BINDING,
                    timeout=2, update_status=False)
        self.assertEqual(bridge.command.await_args_list, [sent, sent])
        self.assertEqual(view.next_capture, 0.)

    async def test_photo_receipt_is_dropped_if_visit_changes_during_command(self):
        request = journal.PhotoInput(PHOTO_SCOPE, 7, PHOTO_BODY)
        for native_only in (False, True):
            host = self.photo_host()

            async def reply(action, *args, **_):
                if native_only:
                    host.last_game[journal.PHOTO_VISIT] += 1
                else:
                    host.zone_epoch = NEXT_VISIT
                fields = (NONCE, action, *args)
                return journal.parse_photo_reply(wire((journal.PHOTO + "-reply", "1", NONCE, *args, "applied")), fields)

            bridge = SimpleNamespace(local_bridge=object(), command=AsyncMock(side_effect=reply))
            view = journal.HostView()
            view.next_capture = 21.
            with self.subTest(native_only=native_only), patch.object(journal.time, "monotonic", return_value=20.1):
                with self.assertRaisesRegex(party.RuleError, "owner_unavailable"):
                    await view.record_photo(host, bridge, "photographer", CHARACTER, NONCE, request.target)
                bridge.command.assert_awaited_once_with(journal.PHOTO, PHOTO_MAP, NONCE, *PHOTO_SOURCE,
                                                        *PHOTO_BINDING, timeout=2, update_status=False)
                self.assertEqual(view.next_capture, 21.)

    def test_native_status_only_exposes_a_positive_host_photo_visit(self):
        bridge = runtime.Bridge(Path("unused"), None)
        for role, phase, visit, expected in (
            ("host", "hosting", str(PHOTO_NATIVE_VISIT), PHOTO_NATIVE_VISIT),
            ("host", "hosting", "0", None),
            ("host", "hosting", str(2**53), None),
            ("client", "connected", str(PHOTO_NATIVE_VISIT), None),
        ):
            status = wire(("schema", "1"), ("seq", "7"), ("session", role, phase, PHOTO_MAP, "0", "1"),
                          ("native-stock-photo-visit", visit))
            with self.subTest(phase=phase, visit=visit):
                self.assertEqual(bridge._parse_status(status, cache=False).get(journal.PHOTO_VISIT), expected)
