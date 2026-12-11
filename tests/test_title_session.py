import asyncio
from contextlib import ExitStack
import os
from pathlib import Path
from tempfile import TemporaryDirectory
import time
from types import SimpleNamespace
import unittest
from unittest.mock import AsyncMock, Mock, patch
import uuid

from test_title_handoff import ready
from tools.silverfish import native_title_entry, runtime, service, title_host_campaigns, title_session
from tools.silverfish.campaign import CampaignReadBusyError
from tools.silverfish.control import Control, status as control_status
from tools.silverfish.join_admission import JoinRefused
from tools.silverfish.native_title_forms import Action, NativeTitleForms
from tools.silverfish.steam_transport import SteamLobbyChanged
from tools.silverfish.title_form_model import Choice, Page
from tools.silverfish.title_handoff import Claim, DESCRIPTOR_FILE, HostDefaults, REQUEST_FILE, TitleHandoff
from tools.silverfish.title_host_forms import HostForms
from tools.silverfish.title_session import STATUS_FILE, SessionPlan, TitleSession, host_plan, join_plan
from tools.silverfish.travel import OBSERVATORY


class TitleBridge:
    wait_for = runtime.Bridge.wait_for

    def __init__(self, directory):
        self.directory = directory
        self.process = self
        self.alive = True
        self.sequence = 1
        self.frozen = False
        self.widget = None

    def poll(self):
        return None if self.alive else 0

    def snapshot(self):
        if not self.frozen:
            self.sequence += 1
        result = ready(self.sequence)
        if self.widget:
            result["native_title_entry"]["widget"] = self.widget
        return result

    async def retire(self):
        self.alive = False


class Child:
    def __init__(self, action):
        self.action = action
        self.role = "host" if action == "host" else "client"
        self.phase = "hosting" if action == "host" else "connected"
        self.state = None
        self.started = asyncio.Event()
        self.finish = asyncio.Event()
        self.cleanup = asyncio.Event()
        self.can_cleanup = asyncio.Event()
        self.can_cleanup.set()
        self.generation = uuid.uuid4().hex
        self.calls = 0

    def publish(self, phase, **extra):
        started = self.state["started_unix"] if self.state else time.time()
        self.state = dict(schema=1, generation=self.generation, pid=os.getpid(), role=self.role,
                          started_unix=started, updated_unix=time.time(), state=phase,
                          active=phase not in ("failed", "stopped"), **extra)

    def ready(self, *, area=OBSERVATORY, **extra):
        self.publish(self.phase, game=dict(state=self.phase, mode=self.role, map=area, sequence=19,
                                           server_connection=self.action == "join"),
                     link_connected=self.action == "join", **extra)

    async def start(self):
        self.calls += 1
        self.publish("starting")
        self.started.set()
        try:
            await self.finish.wait()
        finally:
            self.cleanup.set()
            await self.can_cleanup.wait()
            self.publish("stopped")

    def plan(self, ready_check=lambda state: True):
        return SessionPlan(self.start, lambda: self.state, ready_check)


class TitleSessionTests(unittest.IsolatedAsyncioTestCase):
    def setUp(self):
        self.directory = Path(self.enterContext(TemporaryDirectory()))
        self.bridge = TitleBridge(self.directory)
        self.descriptor_path = self.directory / DESCRIPTOR_FILE
        self.request_path = self.directory / REQUEST_FILE

    async def wait(self, test):
        async with asyncio.timeout(2):
            while not (result := test()):
                await asyncio.sleep(.005)
        return result

    def status(self):
        try:
            return runtime.read_json(self.directory / STATUS_FILE)
        except FileNotFoundError:
            return {}

    def generation(self):
        try:
            return self.descriptor_path.read_text(encoding="ascii").split("\t")[1]
        except FileNotFoundError:
            return None

    def request(self, action, generation, request_id="a" * 32):
        self.request_path.write_bytes(f"1\t{generation}\t{request_id}\t{action}\n".encode("ascii"))

    async def stop(self, task):
        if not task.done():
            task.cancel()
        try:
            await task
        except asyncio.CancelledError:
            pass

    def supervise(self, *, control=None, **plans):
        session = TitleSession(self.bridge, plans, retire_title=self.bridge.retire, poll_interval=.005, control=control)
        task = asyncio.create_task(session.run())
        self.addAsyncCleanup(self.stop, task)
        return session, task

    def read_control(self, control):
        try:
            return runtime.read_json(control.run / "status.json")
        except FileNotFoundError:
            return {}

    def send_control(self, control, command, generation, **fields):
        name = uuid.uuid4().hex + ".json"
        runtime.write_json(control.run / "requests" / name, {
            "generation": control.generation, "action": command, "handoff_generation": generation, **fields,
        })
        return control.run / "responses" / name

    async def control_offer(self, control):
        return await self.wait(lambda: self.read_control(control).get("handoff_generation"))

    async def control_reply(self, response):
        await self.wait(response.is_file)
        return runtime.read_json(response)

    async def test_join_choice_does_not_wait_for_an_abandoned_manage_characters_read(self):
        saved = self.directory.resolve() / "game-user" / "Saved"
        saved.mkdir(parents=True)
        host, join = Child("host"), Child("join")
        stock_snapshot = self.bridge.snapshot

        def snapshot():
            data = stock_snapshot()
            data["save_scope"] = None
            data[native_title_entry.PANEL_KEY] = dict(state="ready", mounted=True, actions=["host", "join"])
            data[native_title_entry.STARTUP_KEY] = dict(map=data["map"], sequence=data["sequence"], saved_directory=str(saved))
            return data

        self.bridge.snapshot = snapshot
        started, released, finished = asyncio.Event(), asyncio.Event(), asyncio.Event()
        account = "76561198000000001"
        entry = title_host_campaigns.CampaignEntry("Camp", "Observatory", "2025-01-01 00:00:00", 1,
                                                   str(uuid.uuid4()), 7)

        async def avatars(accounts):
            self.assertEqual(accounts, {account})
            started.set()
            try:
                await released.wait()
            finally:
                finished.set()
            return {}

        session = TitleSession(self.bridge, {"host": host.plan(), "join": join.plan()}, resident=True,
                               on_title_ready=Mock(), title_saved_directory=saved, poll_interval=.005,
                               host_campaign_scan=lambda: (entry,), profile_avatars=avatars,
                               host_campaign_manage=lambda *_: ((str(uuid.uuid4()), "Scout", "Tester", account),))
        task = asyncio.create_task(session.run())
        self.addAsyncCleanup(self.stop, task)
        catalogue = self.directory / title_host_campaigns.FILE
        await self.wait(catalogue.is_file)
        generation = self.generation()
        request = self.directory / title_host_campaigns.REQUEST
        request.write_bytes(f"1\t{generation}\t{'a' * 32}\tcharacters\tCamp\t{entry.campaign_id}\t7\t-\n".encode("ascii"))
        await self.wait(started.is_set)
        self.request("join", generation, request_id="b" * 32)
        await self.wait(join.started.is_set)
        self.assertFalse(finished.is_set())
        self.assertFalse((self.directory / title_host_campaigns.RESPONSE).exists())
        await self.stop(task)
        self.assertTrue(finished.is_set())
        self.assertFalse((self.directory / title_host_campaigns.RESPONSE).exists())

    async def test_control_select_waits_for_same_advancing_title_and_reports_accepted_then_ready(self):
        control = self.enterContext(Control(self.directory / "control"))
        child = Child("host")
        _, task = self.supervise(control=control, host=child.plan())
        generation = await self.control_offer(control)
        self.assertEqual(self.read_control(control)["generation"], control.generation)
        self.assertEqual(self.read_control(control)["actions"], ["host"])
        denied = self.send_control(control, "title-select", generation, role="join")
        self.assertEqual((await self.control_reply(denied))["error"], "title_unadvertised_action")
        malformed = self.send_control(control, "title-select", generation, role="host", invite="confidential")
        self.assertEqual((await self.control_reply(malformed))["error"], "title_invalid_request")
        self.bridge.frozen = True
        selection = self.send_control(control, "title-select", generation, role="host")
        await self.wait(self.request_path.is_file)
        self.assertFalse(selection.exists() or child.started.is_set())
        self.bridge.frozen = False
        reply = await self.control_reply(selection)
        self.assertEqual(reply["state"], "accepted")
        self.assertEqual(reply["attempt"], dict(action="host", generation=generation, request_id=selection.stem))
        await child.started.wait()
        self.assertTrue(self.bridge.alive)
        child.ready()
        await self.wait(lambda: self.read_control(control).get("state") == "ready")
        self.assertFalse(self.bridge.alive)
        late = self.send_control(control, "title-cancel", generation)
        self.assertEqual((await self.control_reply(late))["error"], "title_launch_not_pending")
        child.finish.set()
        await task
        self.assertFalse(self.read_control(control)["active"])
        self.assertEqual(self.read_control(control)["state"], "stopped")
        events = (control.run / "events.jsonl").read_text()
        self.assertIn('"event": "title_selection_accepted"', events)
        self.assertIn('"event": "title_ready"', events)
        self.assertIn('"event": "title_stopped"', events)
        self.assertNotIn("confidential", events)

    async def test_physical_choice_and_control_cannot_race_to_start_two_children(self):
        control = self.enterContext(Control(self.directory / "control"))
        host, guest = Child("host"), Child("join")
        _, task = self.supervise(control=control, host=host.plan(), join=guest.plan())
        generation = await self.control_offer(control)
        self.bridge.frozen = True
        self.request("host", generation)
        contender = self.send_control(control, "title-select", generation, role="join")
        self.assertEqual((await self.control_reply(contender))["error"], "title_selection_pending")
        self.bridge.frozen = False
        await asyncio.wait_for(host.started.wait(), 1)
        self.assertEqual((host.calls, guest.calls), (1, 0))
        host.ready()
        await self.wait(lambda: self.read_control(control).get("state") == "ready")
        host.finish.set()
        await task

    async def test_control_cancel_is_bound_to_pending_attempt_and_waits_for_owned_cleanup(self):
        control = self.enterContext(Control(self.directory / "control"))
        child = Child("host")
        child.can_cleanup.clear()
        self.addCleanup(child.can_cleanup.set)
        _, task = self.supervise(control=control, host=child.plan())
        generation = await self.control_offer(control)
        selected = await self.control_reply(self.send_control(control, "title-select", generation, role="host"))
        self.assertTrue(selected["ok"])
        await child.started.wait()
        try:
            bad = self.send_control(control, "title-cancel", "b" * 32)
            self.assertEqual((await self.control_reply(bad))["error"], "title_stale_generation")
            cancellation = await self.control_reply(self.send_control(control, "title-cancel", generation))
            self.assertEqual((cancellation["state"], cancellation["attempt"]), ("accepted", selected["attempt"]))
            await child.cleanup.wait()
            self.assertTrue(self.bridge.alive)
            self.assertIsNone(self.generation())
            self.assertFalse(task.done())
        finally:
            child.can_cleanup.set()
        newer = await self.control_offer(control)
        self.assertNotEqual(generation, newer)
        self.assertEqual(self.read_control(control)["last_failure"]["code"], "start_cancelled")
        replay = self.send_control(control, "title-select", generation, role="host")
        self.assertEqual((await self.control_reply(replay))["error"], "title_stale_generation")
        self.assertEqual(child.calls, 1)

    async def test_physical_settings_resolve_before_baseline_and_invalid_choices_are_redacted(self):
        control = self.enterContext(Control(self.directory / "control"))
        child = Child("host")
        old_start, old_status = AsyncMock(), Mock()

        def resolve(claim):
            if claim.host_settings[0] != "verified_campaign":
                raise ValueError("confidential invalid setting")
            return child.plan()

        _, task = self.supervise(control=control, host=SessionPlan(old_start, old_status, lambda _: True, resolve_claim=resolve))
        generation = await self.control_offer(control)
        self.request_path.write_bytes(f"2\t{generation}\t{'a' * 32}\thost\tinvalid\t\t\n".encode())
        current = await self.wait(lambda: (now := self.read_control(control).get("handoff_generation")) and now != generation and now)
        self.assertTrue(self.bridge.alive)
        self.assertEqual(self.read_control(control)["last_failure"]["code"], "title_settings_invalid")
        self.request_path.write_bytes(f"2\t{current}\t{'c' * 32}\thost\tverified_campaign\t127.0.0.1\t7777\n".encode())
        await asyncio.wait_for(child.started.wait(), 1)
        old_status.assert_not_called()
        old_start.assert_not_awaited()
        self.assertNotIn("verified_campaign", str(self.read_control(control)))
        self.assertNotIn("confidential", (control.run / "events.jsonl").read_text())
        child.ready()
        await self.wait(lambda: self.read_control(control).get("state") == "ready")
        child.finish.set()
        await task

    async def test_resident_host_settings_rejection_shows_a_notice_on_the_reoffered_title(self):
        saved = self.directory.resolve() / "game-user" / "Saved"
        saved.mkdir(parents=True)
        stock = self.bridge.snapshot

        def snapshot():
            data = stock()
            data["save_scope"] = None
            data[native_title_entry.PANEL_KEY] = dict(state="ready", mounted=True, actions=["host"])
            data[native_title_entry.STARTUP_KEY] = dict(
                map=data["map"], sequence=data["sequence"], saved_directory=str(saved))
            return data

        def refuse(_claim):
            raise ValueError("private setting")

        self.bridge.snapshot = snapshot
        starter = AsyncMock()
        plan = SessionPlan(starter, lambda: None, lambda _: True, resolve_claim=refuse)
        session = TitleSession(self.bridge, {"host": plan}, resident=True, title_saved_directory=saved,
                               on_title_ready=Mock(), poll_interval=.005)
        task = asyncio.create_task(session.run())
        self.addAsyncCleanup(self.stop, task)
        original = await self.wait(self.generation)
        self.request("host", original)
        await self.wait(lambda: self.generation() and self.generation() != original)
        descriptor = self.descriptor_path.read_text(encoding="ascii")
        self.assertTrue(descriptor.endswith("\tstart-host\n"), descriptor)
        self.assertEqual(self.status()["last_failure"]["code"], "title_settings_invalid")
        self.assertNotIn("private setting", descriptor + str(self.status()))
        starter.assert_not_awaited()

    async def test_retires_title_only_after_exact_child_and_advancing_original_title(self):
        child = Child("host")
        _, task = self.supervise(host=child.plan())
        self.request("host", await self.wait(self.generation))
        await child.started.wait()
        await self.wait(lambda: self.status().get("progress") == "starting")
        self.assertTrue(self.bridge.alive)
        self.assertFalse(self.descriptor_path.exists())
        self.bridge.frozen = True
        child.ready()
        await self.wait(lambda: self.status().get("progress") == "hosting")
        await asyncio.sleep(.025)
        self.assertTrue(self.bridge.alive)
        self.bridge.frozen = False
        await self.wait(lambda: self.status().get("state") == "ready")
        self.assertFalse(self.bridge.alive)
        self.assertFalse(task.done())
        child.finish.set()
        await task
        self.assertEqual(self.status()["state"], "stopped")
        self.assertEqual(child.calls, 1)

    async def test_notifies_original_once_after_advancing_frames_from_the_isolated_panel(self):
        saved = self.directory.resolve() / "game-user" / "Saved"
        saved.mkdir(parents=True)
        original = self.bridge.snapshot
        actions = ["join"]
        renders = 0

        def snapshot():
            nonlocal renders
            renders += 1
            data = original()
            data[native_title_entry.PANEL_KEY] = dict(state="ready", mounted=True, actions=actions)
            data[native_title_entry.STARTUP_KEY] = dict(map=data["map"], sequence=data["sequence"], saved_directory=str(saved))
            return data

        self.bridge.snapshot = snapshot
        notify = Mock()
        session = TitleSession(self.bridge, {"host": Child("host").plan()}, on_title_ready=notify,
                               title_saved_directory=saved, poll_interval=.005)
        task = asyncio.create_task(session.run())
        self.addAsyncCleanup(self.stop, task)
        await self.wait(lambda: renders >= 2)
        notify.assert_not_called()
        self.bridge.frozen = True
        actions = ["host"]
        await self.wait(lambda: renders >= 6)
        notify.assert_not_called()
        self.bridge.frozen = False
        await self.wait(lambda: notify.called)
        self.assertEqual(self.status()["state"], "offered")
        await self.wait(lambda: renders >= 9)
        notify.assert_called_once_with()

    async def test_resident_stop_waits_for_the_file_title_to_report_released_save_scope(self):
        saved = self.directory.resolve() / "game-user" / "Saved"
        saved.mkdir(parents=True)
        child = Child("host")
        original = self.bridge.snapshot
        waiting_for_title = asyncio.Event()
        released = asyncio.Event()

        def snapshot():
            data = original()
            if child.state is not None and not released.is_set():
                if child.state["state"] == "stopped":
                    waiting_for_title.set()
                data.update(child.state.get("game", {}))
                data["save_scope"] = "campaign"
                return data
            data["save_scope"] = None
            data[native_title_entry.PANEL_KEY] = dict(state="ready", mounted=True, actions=["host"])
            data[native_title_entry.STARTUP_KEY] = dict(map=data["map"], sequence=data["sequence"], saved_directory=str(saved))
            return data

        self.bridge.snapshot = snapshot
        session = TitleSession(self.bridge, {"host": child.plan()}, resident=True,
                               on_title_ready=Mock(), title_saved_directory=saved, poll_interval=.005)
        task = asyncio.create_task(session.run())
        self.addAsyncCleanup(self.stop, task)
        offer = await self.wait(self.generation)
        self.request("host", offer)
        await child.started.wait()
        child.ready()
        await self.wait(lambda: self.status().get("state") == "ready")
        child.finish.set()
        await asyncio.wait_for(waiting_for_title.wait(), 1)
        self.assertFalse(task.done())
        released.set()
        await self.wait(lambda: self.generation() and self.generation() != offer)
        self.assertEqual(self.status()["state"], "offered")
        self.assertIsNone(self.status()["last_failure"])

    async def test_native_return_requires_two_exact_stock_samples_after_release(self):
        saved = self.directory.resolve() / "game-user" / "Saved"
        saved.mkdir(parents=True)

        def frame(sequence, *, scope=None, new_menu=False):
            current = ready(sequence)
            current["save_scope"] = scope
            current[native_title_entry.STARTUP_KEY] = dict(
                map=current["map"], sequence=sequence, saved_directory=str(saved))
            if new_menu:
                current[native_title_entry.KEY]["widget"] += "_returned"
            return current

        forms = Mock()
        forms.snapshot.side_effect = (
            frame(40), frame(41, scope="campaign"), frame(42), frame(43, new_menu=True),
            frame(43, new_menu=True), frame(44, new_menu=True),
        )
        self.bridge.wait_for = AsyncMock(side_effect=AssertionError("Native return used the Lua title bridge"))
        session = TitleSession(self.bridge, {}, resident=True, on_title_ready=Mock(),
                               title_saved_directory=saved, native_forms=forms, poll_interval=.005)
        await session._wait_for_solo_return(40)
        self.assertEqual(forms.snapshot.call_count, 6)
        self.bridge.wait_for.assert_not_called()

    async def test_selectable_return_waits_until_the_command_role_is_unowned(self):
        saved = self.directory.resolve() / "game-user" / "Saved"
        saved.mkdir(parents=True)

        def frame(sequence, **marker):
            current = ready(sequence)
            current.update(save_scope=None, **marker)
            current[native_title_entry.STARTUP_KEY] = dict(
                map=current["map"], sequence=sequence, saved_directory=str(saved))
            return current

        forms = Mock()
        forms.snapshot.side_effect = [frame(sequence) for sequence in (41, 42, 43, 44)]
        stale = frame(201, **{runtime.NATIVE_RESIDENT_TITLE_STATUS: True})
        stale[native_title_entry.KEY]["widget"] += "_old"
        self.bridge.status_source = "memory"
        self.bridge.snapshot = Mock(side_effect=[
            frame(200, **{runtime.NATIVE_RESIDENT_HOST_STATUS: True}), stale,
            frame(202, **{runtime.NATIVE_RESIDENT_TITLE_STATUS: True}),
            frame(203, **{runtime.NATIVE_RESIDENT_TITLE_STATUS: True}),
        ])
        session = TitleSession(self.bridge, {}, resident=True, on_title_ready=Mock(),
                               title_saved_directory=saved, native_forms=forms, selectable_roles=True, poll_interval=.005)
        await session._wait_for_solo_return(40)
        self.assertEqual(forms.snapshot.call_count, 4)

    async def test_native_host_load_rejects_a_checkpoint_replaced_after_submit(self):
        saved = self.directory / "Saved"
        saved.mkdir()
        identity = uuid.uuid4()
        entry = title_host_campaigns.CampaignEntry("Trial", "Observatory", "", 1, identity.hex, 5)
        host = HostForms(HostDefaults("Trial", "127.0.0.1", 7777), lambda: (entry,), Mock())
        forms = NativeTitleForms(Mock(lease=7), Mock(), saved, host=host)
        child = Child("host")
        resolve = Mock(side_effect=ValueError("The interrupted campaign checkpoint has changed"))
        plan = SessionPlan(child.start, lambda: child.state, lambda _: True, resolve_claim=resolve)
        session = TitleSession(self.bridge, {"host": plan}, resident=True, native_forms=forms,
                               title_saved_directory=saved, on_title_ready=Mock())
        await host.open()
        browse = await host.handle("browse", {})
        load = next(item.key for item in browse.choices if item.key.startswith("load-"))
        await host.handle(load, {})
        selected = await host.handle("submit", {})

        handoff = TitleHandoff(self.directory, in_memory=True)
        self.assertTrue(handoff.refresh(ready(), {"host": plan}))
        self.assertIsNone(handoff.queue_form(ready(), selected))
        self.assertIsNone(handoff.poll(ready(2)))
        claim = handoff.poll(ready(3))
        self.assertIsNotNone(claim)
        self.assertFalse(await session._launch(claim, (1, "title")))
        resolve.assert_called_once()
        self.assertEqual(resolve.call_args.args[0].expected_checkpoint, (str(identity), entry.revision))
        self.assertFalse(child.started.is_set())
        self.assertEqual(self.status()["last_failure"]["code"], "title_settings_invalid")

    async def test_native_failure_notice_offers_contextual_routes_once(self):
        wire = Mock(lease=7)
        wire.action.return_value = None
        host_page = Page("host-menu", "Host Game", (Choice("new", "New Game"),))
        host = Mock(open=AsyncMock(return_value=host_page), close=AsyncMock())
        steam = Mock()
        steam.poll_invite.return_value = False
        forms = NativeTitleForms(wire, Mock(), self.directory, host=host, steam=steam)
        handoff = Mock()
        await forms.offer("a" * 32, ("host", "join"), {}, notice="recover-host")
        await forms.service(handoff)
        lease, serial, notice = wire.reply.call_args.args
        self.assertEqual((lease, serial, notice.name, notice.focus), (7, 0, "multiplayer-recovery", "host"))
        self.assertIn("Session ended unexpectedly", notice.note)
        self.assertEqual([item.key for item in notice.choices], ["host", "join", "steam-public", "back"])

        await forms._handle(Action(11, notice.name, "host", {}), handoff)
        wire.reply.assert_called_with(7, 11, host_page)
        host.open.assert_awaited_once_with()
        await forms._handle(Action(12, host_page.name, "back", {}), handoff)
        await forms.offer("a" * 32, ("host", "join"), {}, notice="recover-host")
        wire.reply.reset_mock()
        await forms.service(handoff)
        wire.reply.assert_not_called()

    async def test_native_catalogue_wait_can_be_cancelled_and_opened_again(self):
        endpoint = Page("join-address", "Join by Direct IP", (Choice("connect", "Connect"),))
        catalogue = Page("join-catalogue", "Choose Character", (Choice("back", "Back"),))
        started, cancelled = asyncio.Event(), asyncio.Event()

        async def connect(*_args):
            if started.is_set():
                return catalogue
            started.set()
            try:
                await asyncio.Future()
            finally:
                cancelled.set()

        wire = Mock(lease=7)
        form = NativeTitleForms(wire, Mock(), self.directory, settings=Mock())
        form._join = Mock(open=AsyncMock(return_value=endpoint), handle=AsyncMock(side_effect=connect),
                          close=AsyncMock())
        handoff = Mock()
        await form.offer("a" * 32, ("join",), {})
        await form._handle(Action(10, "multiplayer", "join", {}), handoff)
        wire.action.return_value = Action(11, endpoint.name, "connect", {})
        await form.service(handoff)
        await asyncio.wait_for(started.wait(), 1)
        _, serial, progress = wire.reply.call_args.args
        self.assertEqual((serial, progress.focus), (11, "cancel"))
        self.assertEqual(progress.choices, (Choice("cancel", "Cancel"),))
        wire.action.return_value = Action(12, progress.name, "cancel", {})
        await form.service(handoff)
        self.assertTrue(cancelled.is_set())
        wire.reply.assert_called_with(7, 12, "back")
        form._join.close.assert_awaited_once_with(discard_selection=True)

        await form._handle(Action(13, "multiplayer", "join", {}), handoff)
        await form._handle(Action(14, endpoint.name, "connect", {}), handoff)
        wire.reply.assert_called_with(7, 0, catalogue)
        handoff.queue_form.assert_not_called()

    async def test_native_join_failure_returns_to_title_with_the_reason_and_can_retry(self):
        for error, code, hint, warm in (
            (JoinRefused("wipe_in_progress"), "join_refused", "after they respawn", False),
            (JoinRefused("host_map_unavailable"), "join_refused", "Install the same map", False),
            (JoinRefused("host_map_unconfirmed"), "join_refused", "could not check the host's map", False),
            (JoinRefused("host_map_unavailable"), "join_refused", "Install the same map", True),
            (JoinRefused("host_map_unconfirmed"), "join_refused", "could not check the host's map", True),
            (SteamLobbyChanged(), "steam_lobby_closed", "The Steam lobby closed", False),
        ):
            with self.subTest(code=code, reason=getattr(error, "reason", None), warm=warm):
                child = Child("join")
                saved = self.directory.resolve()
                wire = Mock(lease=7)
                wire.action.return_value = None
                forms = NativeTitleForms(wire, Mock(), saved)

                def title_frame():
                    frame = self.bridge.snapshot()
                    frame["save_scope"] = None
                    frame[native_title_entry.STARTUP_KEY] = dict(map=frame["map"], sequence=frame["sequence"],
                                                                 saved_directory=str(saved))
                    return frame

                forms.snapshot = title_frame

                async def fail():
                    if warm:
                        child.ready()
                        await self.wait(lambda: self.status().get("state") == "ready")
                    child.publish("failed", cleanup_failed=False)
                    raise error

                plan = SessionPlan(fail, lambda: child.state, lambda _: warm,
                                   read_game=lambda: (child.state or {}).get("game"))
                session = TitleSession(self.bridge, {"join": plan}, resident=True, native_forms=forms,
                                       title_saved_directory=saved, on_title_ready=Mock(), poll_interval=.005)
                with patch.object(session, "_wait_for_solo_return", wraps=session._wait_for_solo_return) as returned:
                    task = asyncio.create_task(session.run())
                    try:
                        initial = await self.wait(lambda: forms._generation)
                        snapshot = forms.snapshot()
                        request = uuid.uuid4().hex
                        self.assertIsNone(session._handoff.queue_local(snapshot, initial, request, "join"))
                        await self.wait(lambda: wire.reply.called or task.done())
                        if task.done():
                            task.result()
                        returned.assert_awaited_once()
                        self.assertNotEqual(forms._generation, initial)
                        page = wire.reply.call_args.args[-1]
                        self.assertIn(hint.casefold(), page.note.casefold())
                        self.assertEqual(page.focus, "join")
                        expected = dict(action="join", code=code, generation=initial, request_id=request)
                        if code == "join_refused":
                            expected["reason"] = error.reason
                        self.assertEqual(self.status()["last_failure"], expected)
                        self.assertFalse(self.descriptor_path.exists())
                    finally:
                        await self.stop(task)

    async def test_failed_ready_host_reoffers_campaign_only_when_cleanup_is_verified(self):
        saved = self.directory.resolve() / "game-user" / "Saved"
        saved.mkdir(parents=True)
        for cleanup_failed in (False, True):
            with self.subTest(cleanup_failed=cleanup_failed):
                child = Child("host")
                lease = "campaign"

                async def start():
                    nonlocal lease
                    child.publish("starting")
                    child.started.set()
                    await child.finish.wait()
                    lease = None
                    child.publish("failed", stop_reason="host_returned_to_title", cleanup_failed=cleanup_failed)
                    raise RuntimeError("The active co-op host returned to the title")

                def snapshot():
                    data = TitleBridge.snapshot(self.bridge)
                    if child.state and child.state.get("game"):
                        data.update(child.state["game"])
                        data["save_scope"] = lease
                        return data
                    data["save_scope"] = lease if child.state else None
                    data[native_title_entry.PANEL_KEY] = dict(state="ready", mounted=True, actions=["host"])
                    data[native_title_entry.STARTUP_KEY] = dict(
                        map=data["map"], sequence=data["sequence"], saved_directory=str(saved))
                    return data

                self.bridge.snapshot = snapshot
                plan = SessionPlan(start, lambda: child.state, lambda status: True)
                session = TitleSession(self.bridge, {"host": plan}, resident=True,
                                       on_title_ready=Mock(), title_saved_directory=saved, poll_interval=.005)
                task = asyncio.create_task(session.run())
                self.addAsyncCleanup(self.stop, task)
                offer = await self.wait(self.generation)
                self.request("host", offer)
                await child.started.wait()
                child.ready()
                await self.wait(lambda: self.status().get("state") == "ready")
                child.finish.set()
                if cleanup_failed:
                    await asyncio.wait_for(task, 1)
                    self.assertFalse(self.descriptor_path.exists())
                    self.assertEqual(self.status()["last_failure"]["code"], "cleanup_unverified")
                else:
                    await self.wait(lambda: self.generation() and self.generation() != offer)
                    self.assertFalse(task.done())
                    self.assertIn("\trecover-host\n", self.descriptor_path.read_text(encoding="ascii"))
                    self.assertEqual(self.status()["last_failure"]["code"], "session_failed")
                    await self.stop(task)

    async def test_ready_native_host_offers_resume_after_a_clean_runtime_failure(self):
        identity = str(uuid.uuid4())
        saved = self.directory / "Saved"
        saved.mkdir()
        for reason, state, revision, cleanup_failed, recoverable in (
            ("host_session_failed", "failed", 5, False, True),
            ("host_returned_to_title", "failed", 5, False, True),
            ("host_session_failed", "failed", 0, False, False),
            ("host_session_failed", "failed", 5, True, False),
            ("native_checkpoint_unsafe", "failed", 5, False, True),
            ("native_checkpoint_unsafe", "stopped", 5, False, True),
            ("native_checkpoint_unsafe", "stopped", 0, False, False),
            ("native_checkpoint_unsafe", "failed", 5, True, False),
        ):
            with self.subTest(reason=reason, state=state, revision=revision, cleanup_failed=cleanup_failed):
                child = Child("host")

                async def start():
                    child.publish("starting")
                    child.started.set()
                    await child.finish.wait()
                    child.publish(state, stop_reason=reason, cleanup_failed=cleanup_failed,
                                  campaign={"campaign_id": identity, "revision": revision})
                    if state == "failed":
                        raise RuntimeError(reason)

                recovered = Mock()
                recover = Mock(return_value=recovered)
                plan = SessionPlan(start, lambda: child.state, lambda _: True,
                                   read_game=lambda: (child.state or {}).get("game"), recover_host=recover)
                session = TitleSession(self.bridge, {"host": plan}, resident=True, native_forms=Mock(),
                                       title_saved_directory=saved, on_title_ready=Mock(), poll_interval=.005)
                claim = Claim("host", "a" * 32, "b" * 32, plan)
                with patch.object(session, "_wait_for_solo_return", new_callable=AsyncMock) as returned:
                    task = asyncio.create_task(session._launch(claim, (1, "title")))
                    try:
                        await child.started.wait()
                        child.ready()
                        await self.wait(lambda: self.status().get("state") == "ready")
                    finally:
                        child.finish.set()
                        unsafe = await asyncio.wait_for(task, 1)

                self.assertEqual(unsafe, cleanup_failed)
                if cleanup_failed:
                    returned.assert_not_awaited()
                else:
                    returned.assert_awaited_once_with(1)
                recover.assert_not_called()
                if recoverable:
                    self.assertEqual(session._notice, "recover-host")
                    self.assertIsNotNone(session._recover_host)
                    self.assertIs(session._recover_host(), recovered)
                    recover.assert_called_once_with((identity, revision))
                else:
                    self.assertIsNone(session._recover_host)

    async def test_failed_host_recovery_can_retry_after_proven_cleanup(self):
        saved = self.directory / "Saved"
        saved.mkdir()
        for cleanup_failed in (False, True):
            with self.subTest(cleanup_failed=cleanup_failed):
                failed, resumed = Child("host"), Child("host")

                async def fail_start():
                    failed.publish("starting")
                    await asyncio.sleep(.01)
                    failed.publish("failed", stop_reason="host_session_failed", cleanup_failed=cleanup_failed)
                    raise OSError("Could not open the recovered host listener")

                first = SessionPlan(fail_start, lambda: failed.state, lambda _: True)
                second = SessionPlan(resumed.start, lambda: resumed.state, lambda _: True,
                                     read_game=lambda: resumed.state.get("game"))
                wire = Mock(lease=7)
                forms = NativeTitleForms(wire, Mock(), self.directory)
                forms.snapshot = self.bridge.snapshot
                session = TitleSession(self.bridge, {"host": first}, resident=True, native_forms=forms,
                                       title_saved_directory=saved, on_title_ready=Mock(), poll_interval=.005)
                recover = session._recover_host = Mock(side_effect=[first, second])
                claim = Claim("host", "a" * 32, "b" * 32, first, recover_host=True)

                with patch.object(session, "_wait_for_solo_return", new_callable=AsyncMock):
                    unsafe = await session._launch(claim, (1, "title"))
                    self.assertEqual(unsafe, cleanup_failed)
                    if cleanup_failed:
                        self.assertIsNone(session._recover_host)
                        continue

                    self.assertIs(session._recover_host, recover)
                    handoff = TitleHandoff(self.directory, in_memory=True)
                    title = self.bridge.snapshot()
                    self.assertTrue(handoff.refresh(title, {"host": first}))
                    self.assertTrue(await forms.offer(handoff.generation, ("host",), title,
                                                      notice=session._notice, can_resume_host=True))
                    self.assertTrue(forms._show_notice())
                    page = wire.reply.call_args.args[-1]
                    self.assertEqual(page.focus, "resume-host")
                    self.assertIn("Could not resume", page.note)
                    await forms._handle(Action(13, page.name, "resume-host", {}), handoff)
                    self.assertIsNone(handoff.poll(self.bridge.snapshot()))
                    retry = handoff.poll(self.bridge.snapshot())
                    self.assertTrue(retry.recover_host)
                    task = asyncio.create_task(session._launch(retry, (1, "title")))
                    try:
                        await resumed.started.wait()
                        resumed.ready()
                        await self.wait(lambda: self.status().get("state") == "ready")
                    finally:
                        resumed.finish.set()
                        self.assertFalse(await asyncio.wait_for(task, 1))
                    self.assertEqual(recover.call_count, 2)
                    self.assertIsNone(session._recover_host)

    async def test_checkpoint_read_lock_keeps_the_recovery_choice_without_starting_the_game(self):
        saved = self.directory / "Saved"
        saved.mkdir()
        child = Child("host")
        plan = child.plan()
        forms = NativeTitleForms(Mock(lease=7), Mock(), saved)
        forms.snapshot = self.bridge.snapshot
        session = TitleSession(self.bridge, {"host": plan}, resident=True, native_forms=forms,
                               title_saved_directory=saved, on_title_ready=Mock(), poll_interval=.005)
        resolve = session._recover_host = Mock(side_effect=[CampaignReadBusyError("locked stock generation"),
                                                           ValueError("The interrupted campaign checkpoint has changed")])
        claim = Claim("host", "a" * 32, "b" * 32, plan, recover_host=True)
        self.assertFalse(await session._launch(claim, (1, "title")))
        self.assertEqual(self.status()["last_failure"]["code"], "checkpoint_read_busy")
        self.assertEqual(session._notice, "retry-recover-host")
        self.assertIs(session._recover_host, resolve)
        self.assertEqual(child.calls, 0)

        self.assertFalse(await session._launch(claim, (1, "title")))
        self.assertEqual(self.status()["last_failure"]["code"], "title_settings_invalid")
        self.assertIsNone(session._recover_host)
        self.assertEqual(child.calls, 0)

    async def test_early_host_recovery_failure_requires_a_fresh_unowned_title_to_retry(self):
        saved = self.directory.resolve() / "Saved"
        saved.mkdir()
        for condition in ("ready", "stale", "owned"):
            with self.subTest(condition=condition):
                child = Child("host")
                child.publish("stopped")  # Status from the previous host.
                original = self.bridge.sequence

                async def fail_before_status():
                    raise TimeoutError("Could not observe the native startup lease")

                def snapshot():
                    frame = self.bridge.snapshot()
                    if condition == "stale":
                        frame["sequence"] = original
                    frame["save_scope"] = "c" * 32 if condition == "owned" else None
                    frame[native_title_entry.STARTUP_KEY] = dict(
                        map=frame["map"], sequence=frame["sequence"], saved_directory=str(saved))
                    return frame

                plan = SessionPlan(fail_before_status, lambda: child.state, lambda _: True)
                forms = NativeTitleForms(Mock(lease=7), Mock(), saved)
                forms.snapshot = snapshot
                session = TitleSession(self.bridge, {"host": plan}, resident=True, native_forms=forms,
                                       title_saved_directory=saved, on_title_ready=Mock(), poll_interval=.005)
                recover = session._recover_host = Mock(return_value=plan)
                claim = Claim("host", "a" * 32, "b" * 32, plan, recover_host=True)

                with patch.object(title_session, "_TITLE_RETURN_WAIT", .1):
                    unsafe = await session._launch(claim, (original, "title"))
                self.assertEqual(self.status()["last_failure"]["error_type"], "TimeoutError")
                if condition == "ready":
                    self.assertFalse(unsafe)
                    self.assertIs(session._recover_host, recover)
                    self.assertEqual(session._notice, "retry-recover-host")
                    self.assertEqual(self.status()["last_failure"]["code"], "launch_failed")
                else:
                    self.assertTrue(unsafe)
                    self.assertIsNone(session._recover_host)
                    self.assertEqual(self.status()["state"], "cleanup_unverified")

    async def test_stalled_or_cancelled_host_recovery_reoffers_resume_only_from_a_safe_title(self):
        saved = self.directory.resolve() / "Saved"
        saved.mkdir()
        cases = (
            ("startup_stalled", "ready"),
            ("startup_stalled", "owned"),
            ("startup_timeout", "ready"),
            ("start_cancelled", "ready"),
            ("start_cancelled", "owned"),
            ("start_cancelled", "cleaned"),
        )
        for failure, outcome in cases:
            with self.subTest(failure=failure, outcome=outcome):
                child = Child("host")
                child.publish("stopped")  # The previous attempt left a status behind.
                started, finished = asyncio.Event(), asyncio.Event()
                original = self.bridge.sequence

                async def start():
                    if outcome == "cleaned":
                        child.state = None
                        child.publish("starting")
                    started.set()
                    try:
                        await asyncio.Future()
                    finally:
                        if outcome == "cleaned":
                            child.publish("stopped")
                        finished.set()

                def snapshot():
                    frame = self.bridge.snapshot()
                    frame["save_scope"] = "c" * 32 if outcome == "owned" else None
                    frame[native_title_entry.STARTUP_KEY] = dict(
                        map=frame["map"], sequence=frame["sequence"], saved_directory=str(saved))
                    return frame

                plan = SessionPlan(start, lambda: child.state, lambda _: True)
                forms = NativeTitleForms(Mock(lease=7), Mock(), saved)
                forms.snapshot = snapshot
                session = TitleSession(self.bridge, {"host": plan}, resident=True, native_forms=forms,
                                       title_saved_directory=saved, on_title_ready=Mock(), poll_interval=.005,
                                       startup_timeout=.04 if failure == "startup_timeout" else .5,
                                       stall_timeout=.5 if failure == "startup_timeout" else .04)
                recover = session._recover_host = Mock(return_value=plan)
                claim = Claim("host", "a" * 32, "b" * 32, plan, recover_host=True)
                with patch.object(title_session, "_TITLE_RETURN_WAIT", .08):
                    attempt = asyncio.create_task(session._launch(claim, (original, "title")))
                    await asyncio.wait_for(started.wait(), 1)
                    if failure == "start_cancelled":
                        self.assertTrue(session.cancel_start())
                    unsafe = await asyncio.wait_for(attempt, 1)
                self.assertTrue(finished.is_set())
                self.assertEqual(unsafe, outcome == "owned")
                recover.assert_called_once_with()
                if unsafe:
                    self.assertIsNone(session._recover_host)
                    self.assertEqual(self.status()["state"], "cleanup_unverified")
                else:
                    self.assertIs(session._recover_host, recover)
                    self.assertEqual(self.status()["last_failure"]["code"], failure)
                    self.assertEqual(session._notice, "recover-host" if failure == "start_cancelled"
                                     else "retry-recover-host")

    async def test_unreachable_host_reopens_join_routes_after_stock_title_is_ready(self):
        await self._verify_guest_join_recovery("host_unreachable", "reconnect-join", "Could not reconnect")

    async def test_host_loss_before_first_arrival_reopens_join_with_recovery_notice(self):
        await self._verify_guest_join_recovery("host_unreachable", "reconnect-join",
                                               "Could not reconnect", before_ready=True)

    async def test_host_interruption_before_first_arrival_reopens_join_with_recovery_notice(self):
        await self._verify_guest_join_recovery("host_session_interrupted", "recover-join",
                                               "The session ended unexpectedly", before_ready=True)

    async def test_guest_title_retry_exhaustion_reopens_join_routes(self):
        await self._verify_guest_join_recovery("guest_title_retry_exhausted", "retry-guest-join", "Your game returned")

    async def test_initial_guest_title_retry_exhaustion_reopens_join_routes(self):
        await self._verify_guest_join_recovery("native_guest_initial_attachment_failed", "retry-initial-join",
                                               "Your game returned to the main menu before joining", before_ready=True)

    async def test_late_stock_title_reopens_multiplayer_after_verified_cleanup(self):
        saved = self.directory.resolve() / "Saved"
        saved.mkdir()
        title_snapshot = self.bridge.snapshot
        self.bridge.status_source = "memory"
        cases = (
            ("join", False, "native_guest_initial_attachment_failed", RuntimeError("The guest could not connect"),
             "retry-initial-join", "failed"),
            ("join", False, None, JoinRefused("party_full"), "refusal-party_full-join", "failed"),
            ("join", True, "guest_left", None, None, "stopped"),
            ("host", True, "host_session_ended", None, None, "stopped"),
        )
        for action, warm, reason, error, notice, outcome in cases:
            with self.subTest(action=action, reason=reason, error=type(error).__name__):
                child = Child(action)
                release_title = asyncio.Event()

                def snapshot():
                    frame = title_snapshot()
                    frame["save_scope"] = None
                    frame[native_title_entry.STARTUP_KEY] = dict(
                        map=frame["map"], sequence=frame["sequence"], saved_directory=str(saved))
                    owned = (runtime.NATIVE_RESIDENT_HOST_STATUS if action == "host"
                             else runtime.NATIVE_RESIDENT_GUEST_STATUS)
                    frame[runtime.NATIVE_RESIDENT_TITLE_STATUS if release_title.is_set() else owned] = True
                    return frame

                async def start():
                    child.publish("starting")
                    child.started.set()
                    await child.finish.wait()
                    child.publish("failed" if error else "stopped", stop_reason=reason, cleanup_failed=False)
                    if error:
                        raise error
                    return reason

                self.bridge.snapshot = snapshot
                plan = SessionPlan(start, lambda: child.state, lambda _: True,
                                   read_game=lambda: child.state.get("game") if child.state else None)
                forms = NativeTitleForms(Mock(lease=4), Mock(), saved)
                forms.snapshot = snapshot
                session = TitleSession(self.bridge, {action: plan}, resident=True, native_forms=forms,
                                       selectable_roles=True, title_saved_directory=saved, on_title_ready=Mock(),
                                       poll_interval=.005)
                claim = Claim(action, "a" * 32, "b" * 32, plan)
                (self.directory / STATUS_FILE).unlink(missing_ok=True)
                with patch.object(title_session, "_TITLE_RETURN_WAIT", .03):
                    task = asyncio.create_task(session._launch(claim, (1, "title")))
                    try:
                        await asyncio.wait_for(child.started.wait(), 1)
                        if warm:
                            child.ready()
                            await self.wait(lambda: self.status().get("state") == "ready")
                        child.finish.set()
                        await self.wait(lambda: self.status().get("state") in {"waiting_title", "cleanup_unverified"})
                        self.assertFalse(task.done())
                        self.assertIsNone(session._notice)
                        release_title.set()
                        self.assertFalse(await asyncio.wait_for(task, 1))
                    finally:
                        await self.stop(task)
                self.assertEqual(session._notice, notice)
                self.assertEqual(self.status()["state"], outcome)

    async def _verify_guest_join_recovery(self, reason, notice, message, *, before_ready=False):
        saved = self.directory / "Saved"
        saved.mkdir()
        child = Child("join")

        async def start():
            child.publish("starting")
            child.started.set()
            await child.finish.wait()
            if reason == "native_guest_initial_attachment_failed":
                child.publish("failed", stop_reason=reason, cleanup_failed=False)
                raise RuntimeError("The game could not finish joining after repeated attempts")
            child.publish("stopped", stop_reason=reason)

        plan = SessionPlan(start, lambda: child.state, lambda _: True,
                           read_game=lambda: (child.state or {}).get("game"))
        wire = Mock(lease=4)
        forms = NativeTitleForms(wire, Mock(), saved)
        session = TitleSession(self.bridge, {"join": plan}, resident=True, native_forms=forms,
                               title_saved_directory=saved, on_title_ready=Mock(), poll_interval=.005)
        claim = Claim("join", "a" * 32, "b" * 32, plan)
        with patch.object(session, "_wait_for_solo_return", new_callable=AsyncMock) as returned:
            task = asyncio.create_task(session._launch(claim, (1, "title")))
            await child.started.wait()
            if not before_ready:
                child.ready()
                await self.wait(lambda: self.status().get("state") == "ready")
            child.finish.set()
            self.assertFalse(await asyncio.wait_for(task, 1))
            returned.assert_awaited_once_with(1)

        self.assertEqual(session._notice, notice)
        handoff = TitleHandoff(self.directory, in_memory=True)
        title = self.bridge.snapshot()
        self.assertTrue(handoff.refresh(title, {"join": plan}, notice=session._notice))
        self.assertTrue(await forms.offer(handoff.generation, ("join",), title, notice=session._notice))
        self.assertTrue(forms._show_notice())
        page = wire.reply.call_args.args[-1]
        self.assertEqual(page.focus, "join")
        self.assertIn(message, page.note)

    async def test_native_recovery_button_claims_only_the_current_host_offer(self):
        wire = Mock(lease=7)
        forms = NativeTitleForms(wire, Mock(), self.directory)
        forms.snapshot = self.bridge.snapshot
        handoff = TitleHandoff(self.directory, in_memory=True)
        snapshot = forms.snapshot()
        plan = Mock()
        self.assertTrue(handoff.refresh(snapshot, {"host": plan}, notice="recover-host"))
        self.assertTrue(await forms.offer(handoff.generation, ("host",), snapshot,
                                          notice="recover-host", can_resume_host=True))
        self.assertTrue(forms._show_notice())
        recovery = wire.reply.call_args.args[2]
        self.assertEqual(recovery.focus, "resume-host")
        self.assertEqual(recovery.choices[0], Choice("resume-host", "Resume Last Save"))
        await forms._handle(Action(11, recovery.name, "resume-host", {}), handoff)
        wire.reply.assert_called_with(7, 11, "launch")
        self.assertIsNone(handoff.poll(forms.snapshot()))
        claim = handoff.poll(forms.snapshot())
        self.assertTrue(claim.recover_host)
        self.assertIs(claim.binding, plan)
        self.assertIsNone(handoff.poll(forms.snapshot()))

    async def test_resident_host_uses_its_live_bridge_while_the_title_file_stays_stale(self):
        saved = self.directory.resolve() / "game-user" / "Saved"
        saved.mkdir(parents=True)
        old_title = self.bridge.snapshot
        child = Child("host")
        read_game = Mock(return_value=None)
        reading_release = asyncio.Event()
        released = asyncio.Event()
        elapsed = 0.0
        clock = Mock(wraps=time)
        clock.monotonic.side_effect = lambda: elapsed

        def file_snapshot():
            # Non-headless resident sessions stop mirroring gameplay to the old title file.
            data = old_title()
            data["save_scope"] = None
            if child.cleanup.is_set() and not released.is_set():
                reading_release.set()
                data["save_scope"] = "campaign"
            data[native_title_entry.PANEL_KEY] = dict(state="ready", mounted=True, actions=["host"])
            data[native_title_entry.STARTUP_KEY] = dict(map=data["map"], sequence=data["sequence"], saved_directory=str(saved))
            return data

        self.bridge.snapshot = file_snapshot
        plan = SessionPlan(child.start, lambda: child.state, lambda _: True, read_game=read_game)
        with patch.object(title_session, "time", clock):
            session = TitleSession(self.bridge, {"host": plan}, resident=True, title_saved_directory=saved,
                                   on_title_ready=Mock(), poll_interval=.005, startup_timeout=1, stall_timeout=.5)
            task = asyncio.create_task(session.run())
            self.addAsyncCleanup(self.stop, task)
            offer = await self.wait(self.generation)
            self.request("host", offer)
            await child.started.wait()
            self.bridge.frozen = True
            child.ready(area="/CommunityMaps/Shelter")
            await self.wait(lambda: self.status().get("progress") == "hosting")
            live = child.state["game"]
            for update in ({"sequence": 18}, {"map": "/Game/DifferentMap"}, {"mode": "client"}):
                read_game.reset_mock()
                read_game.return_value = {**live, **update}
                await self.wait(lambda: read_game.called)
                self.assertEqual(self.status()["state"], "starting")

            read_game.return_value = {**live, "sequence": 20}
            await self.wait(lambda: self.status().get("state") == "ready")
            elapsed = 2.0
            await asyncio.sleep(0)
            self.assertFalse(child.cleanup.is_set())
            self.assertFalse(task.done())
            self.assertFalse(session.cancel_start())
            self.assertEqual(self.bridge.snapshot()["map"], native_title_entry.MAP)

            child.finish.set()
            await asyncio.wait_for(reading_release.wait(), 1)
            self.assertIsNone(self.generation())
            released.set()
            self.bridge.frozen = False
            await self.wait(lambda: self.generation() and self.generation() != offer)
            self.assertIsNone(self.status()["last_failure"])

    async def test_live_native_creator_extends_watchdog_while_progress_status_is_unchanged(self):
        saved = self.directory / "game-user" / "Saved"
        saved.mkdir(parents=True)
        child = Child("host")
        reader = Mock(return_value=None)
        plan = SessionPlan(child.start, lambda: child.state, lambda _: True, read_game=reader)
        session = TitleSession(self.bridge, {"host": plan}, resident=True, poll_interval=.005,
                                   title_saved_directory=saved, on_title_ready=Mock())
        session._wait_for_solo_return = AsyncMock()
        claim = Claim("host", "a" * 32, "b" * 32, plan, stock_creator=True, steam_access="public")
        frame = {runtime.NATIVE_RESIDENT_HOST_STATUS: True, "mode": "host", "state": "opening",
                 "map": title_session._CREATOR_MAP, "server_connection": False, "sequence": 100,
                 "save_scope": "c" * 32,
                 "native_stock_creator": {"state": "creating", "map": None, "working_slot": "SFCoopLive_" + "d" * 32}}
        elapsed = 0.
        with patch.object(title_session, "time", Mock(wraps=time, monotonic=lambda: elapsed)):
            task = asyncio.create_task(session._launch(claim, (1, None)))
            self.addAsyncCleanup(self.stop, task)
            await child.started.wait()
            child.publish("character_creation", game=frame)
            for i, elapsed in enumerate((0., 40., 80., 120., 160., 200.)):
                reader.return_value = {**frame, "sequence": 101 + i}
                reader.reset_mock()
                await self.wait(lambda: reader.called or task.done())
                self.assertFalse(task.done())
                self.assertFalse(child.cleanup.is_set())
                self.assertEqual(self.status()["progress"], "character_creation")
            self.assertTrue(session.cancel_start())
            self.assertFalse(await asyncio.wait_for(task, 1))
        self.assertTrue(child.cleanup.is_set())
        self.assertEqual(self.status()["last_failure"]["code"], "start_cancelled")

    async def test_title_keeps_the_confirmed_second_guest_join_alive_past_the_first_stall_window(self):
        saved = self.directory / "game-user" / "Saved"
        saved.mkdir(parents=True)
        character = "c" * 32
        joining = dict(mode="client", state="joining", map=runtime.MENU, save_scope=character,
                       server_connection=False, sequence=10, **{runtime.NATIVE_RESIDENT_GUEST_STATUS: True})
        retry = dict(joining, sequence=20)
        connected = dict(retry, state="connected", map=OBSERVATORY, sequence=21, server_connection=True)
        retry_allowed, arrived, finish = asyncio.Event(), asyncio.Event(), asyncio.Event()
        frame = joining
        elapsed = 0.

        async def wait_for_game(predicate, *, timeout):
            nonlocal frame
            if frame is joining:
                self.assertFalse(predicate(frame))
                raise TimeoutError
            await arrived.wait()
            frame = connected
            self.assertTrue(predicate(frame))
            return frame

        with ExitStack() as resources:
            worker = client = None
            bridge = SimpleNamespace(local_bridge=object(), resident_guest_lifecycle=True,
                                     process=self.bridge, snapshot=lambda: frame,
                                     command=AsyncMock(side_effect=[joining, retry]),
                                     wait_for=wait_for_game)
            transport = SimpleNamespace(address=("127.0.0.1", 31000), connected=False, game_access=True,
                                        session_end=None, reset_game_endpoint=Mock(), game_packets_sent=1,
                                        game_packets_received=1, game_local_datagrams=1)
            async def start():
                nonlocal frame, worker, client
                worker = resources.enter_context(Control(self.directory / "guest-run", resident=True))
                client = service.Client(worker, transport, {"character_id": character, "native_zones": True}, bridge)
                client.host_session, client.zone_epoch, client.expected_zone = "a" * 32, "b" * 32, OBSERVATORY
                worker.status(active=True, role="client", state="starting", character_id=character)
                with self.assertRaises(TimeoutError):
                    await client.open_game_link()
                await retry_allowed.wait()
                frame = retry
                await client.open_game_link()
                worker.status(active=True, role="client", state="connected", character_id=character,
                              game=client.last_game, link_connected=True, gameplay_fresh=True)
                await finish.wait()

            def status():
                return control_status(worker.run) if worker is not None else None

            plan = SessionPlan(start, status, lambda item: item["character_id"] == character, read_game=bridge.snapshot)
            session = TitleSession(self.bridge, {"join": plan}, resident=True, poll_interval=.005,
                                   title_saved_directory=saved, on_title_ready=Mock())
            session._wait_for_solo_return = AsyncMock()
            claim = Claim("join", "a" * 32, "b" * 32, plan)
            with patch.object(title_session, "time", Mock(wraps=time, monotonic=lambda: elapsed)), \
                    patch.object(session, "_publish", wraps=session._publish) as publish:
                task = asyncio.create_task(session._launch(claim, (1, None)))
                try:
                    await self.wait(lambda: publish.call_count >= 2 or task.done())
                    self.assertEqual(status().get("game"), joining)
                    disk = (worker.run / "status.json").read_bytes()
                    elapsed = 35.
                    publish.reset_mock()
                    retry_allowed.set()
                    await self.wait(lambda: publish.called or task.done())
                    self.assertEqual(status().get("game"), retry)
                    self.assertEqual((worker.run / "status.json").read_bytes(), disk)

                    elapsed = 61.
                    arrived.set()
                    await self.wait(lambda: self.status().get("state") == "ready" or task.done())
                    self.assertFalse(task.done())
                    self.assertEqual(client.game_visit, ("a" * 32, "b" * 32, OBSERVATORY))
                    finish.set()
                    await asyncio.wait_for(task, 1)
                finally:
                    await self.stop(task)

    async def test_only_an_advancing_frame_from_the_bound_creator_can_extend_its_watchdog(self):
        saved = self.directory / "game-user" / "Saved"
        saved.mkdir(parents=True)
        for mismatch in ("stale", "scope", "slot", "map", "state", "native"):
            with self.subTest(mismatch=mismatch):
                child = Child("host")
                reader = Mock(return_value=None)
                plan = SessionPlan(child.start, lambda: child.state, lambda _: True, read_game=reader)
                session = TitleSession(self.bridge, {"host": plan}, resident=True, poll_interval=.005,
                                   title_saved_directory=saved, on_title_ready=Mock())
                session._wait_for_solo_return = AsyncMock()
                claim = Claim("host", "a" * 32, "b" * 32, plan, stock_creator=True)
                frame = {runtime.NATIVE_RESIDENT_HOST_STATUS: True, "mode": "host", "state": "opening",
                         "map": title_session._CREATOR_MAP, "server_connection": False,
                         "sequence": 100, "save_scope": "c" * 32,
                         "native_stock_creator": {"state": "creating", "map": None,
                                                  "working_slot": "SFCoopLive_" + "d" * 32}}
                update = {"stale": {"sequence": 101}, "scope": {"save_scope": "e" * 32},
                          "slot": {"native_stock_creator": {**frame["native_stock_creator"],
                                                           "working_slot": "SFCoopLive_" + "e" * 32}},
                          "map": {"map": OBSERVATORY}, "state": {"state": "hosting"},
                          "native": {runtime.NATIVE_RESIDENT_HOST_STATUS: False}}[mismatch]
                elapsed = 0.
                with patch.object(title_session, "time", Mock(wraps=time, monotonic=lambda: elapsed)):
                    task = asyncio.create_task(session._launch(claim, (1, None)))
                    self.addAsyncCleanup(self.stop, task)
                    await child.started.wait()
                    child.publish("character_creation", game=frame)
                    reader.return_value = {**frame, "sequence": 101}
                    await self.wait(lambda: reader.called or task.done())
                    self.assertTrue(reader.called)
                    elapsed = 30.
                    reader.return_value = {**frame, "sequence": 102, **update}
                    reader.reset_mock()
                    await self.wait(lambda: reader.called or task.done())
                    self.assertFalse(task.done())
                    elapsed = 61.
                    self.assertFalse(await asyncio.wait_for(task, 1))
                self.assertTrue(child.cleanup.is_set())
                self.assertEqual(self.status()["last_failure"]["code"], "startup_stalled")

    async def test_refuses_a_stock_title_that_reports_the_wrong_effective_save_directory(self):
        saved = self.directory.resolve() / "game-user" / "Saved"
        foreign = self.directory.resolve() / "another-profile" / "Saved"
        for path in (saved, foreign):
            path.mkdir(parents=True)
        original = self.bridge.snapshot

        def snapshot():
            data = original()
            data[native_title_entry.PANEL_KEY] = dict(state="ready", mounted=True, actions=["host"])
            data[native_title_entry.STARTUP_KEY] = dict(map=data["map"], sequence=data["sequence"], saved_directory=str(foreign))
            return data

        self.bridge.snapshot = snapshot
        notify = Mock()
        session = TitleSession(self.bridge, {"host": Child("host").plan()}, on_title_ready=notify,
                               title_saved_directory=saved, poll_interval=.005)
        with self.assertRaisesRegex(ValueError, "effective Unreal save directory"):
            await asyncio.wait_for(session.run(), 1)
        self.assertFalse(self.descriptor_path.exists())
        notify.assert_not_called()

    async def test_launch_failure_keeps_title_and_supplies_fresh_generation(self):
        calls = 0

        async def fail():
            nonlocal calls
            calls += 1
            raise RuntimeError("private invitation C:\\private\\invite secret")

        _, task = self.supervise(join=SessionPlan(fail, lambda: None, lambda state: True))
        previous = await self.wait(self.generation)
        self.request("join", previous)
        await self.wait(lambda: self.generation() and self.generation() != previous)
        status = self.status()
        self.assertEqual(status["last_failure"], {
            "action": "join", "code": "launch_failed", "generation": previous, "request_id": "a" * 32,
        })
        self.assertNotIn("private", str(status))
        self.assertTrue(self.bridge.alive)
        self.request("join", previous)
        await self.wait(lambda: not self.request_path.exists())
        self.assertEqual(calls, 1)
        self.assertFalse(task.done())

    async def test_attempt_cancellation_waits_for_owned_cleanup_and_reoffers(self):
        child = Child("host")
        child.can_cleanup.clear()
        self.addCleanup(child.can_cleanup.set)
        session, task = self.supervise(host=child.plan())
        previous = await self.wait(self.generation)
        try:
            self.request("host", previous)
            await child.started.wait()
            await self.wait(lambda: self.status().get("progress") == "starting")
            self.assertTrue(session.cancel_start())
            await child.cleanup.wait()
            self.assertFalse(self.descriptor_path.exists())
            self.assertTrue(self.bridge.alive)
        finally:
            child.can_cleanup.set()
        await self.wait(lambda: self.generation() and self.generation() != previous)
        self.assertEqual(self.status()["last_failure"]["code"], "start_cancelled")
        self.assertFalse(session.cancel_start())
        self.assertFalse(task.done())

    async def test_supervisor_cancellation_during_teardown_leaves_title_alive(self):
        child = Child("host")
        child.can_cleanup.clear()
        self.addCleanup(child.can_cleanup.set)
        session = TitleSession(self.bridge, {"host": child.plan()}, retire_title=self.bridge.retire, poll_interval=.005)
        task = asyncio.create_task(session.run())
        try:
            self.request("host", await self.wait(self.generation))
            await child.started.wait()
            self.assertTrue(session.cancel_start())
            await child.cleanup.wait()
            task.cancel()
            await asyncio.sleep(.02)
            self.assertFalse(task.done())
        finally:
            child.can_cleanup.set()
        with self.assertRaises(asyncio.CancelledError):
            await asyncio.wait_for(task, 1)
        self.assertEqual(child.state["state"], "stopped")
        self.assertEqual(self.status()["state"], "cancelled")
        self.assertTrue(self.bridge.alive)
        self.assertFalse(self.descriptor_path.exists())

    async def test_join_waits_for_current_link_and_exact_character(self):
        child = Child("join")
        selected = str(uuid.uuid4())
        _, task = self.supervise(join=child.plan(lambda state: state.get("character_id") == selected))
        self.request("join", await self.wait(self.generation))
        await child.started.wait()
        child.publish("waiting_for_host")
        await self.wait(lambda: self.status().get("progress") == "waiting_for_host")
        child.ready(character_id=str(uuid.uuid4()))
        await self.wait(lambda: self.status().get("progress") == "connected")
        await asyncio.sleep(.02)
        self.assertTrue(self.bridge.alive)
        child.ready(character_id=selected, area="/CommunityMaps/Shelter")
        await self.wait(lambda: not self.bridge.alive)
        child.finish.set()
        await task

    async def test_verified_runtime_retirement_wait_extends_deadlines_and_stays_cancellable(self):
        control = self.enterContext(Control(self.directory / "control"))
        replacement, stalled = Child("join"), Child("join")
        attempts = iter((replacement, stalled))
        plan = SessionPlan(
            replacement.start,
            lambda: replacement.state,
            lambda _: True,
            resolve_claim=lambda _: next(attempts).plan(),
        )
        elapsed = 0.0
        clock = Mock(wraps=time)
        clock.monotonic.side_effect = lambda: elapsed

        async def advance(seconds):
            nonlocal elapsed
            frame = self.bridge.sequence
            elapsed += seconds
            await self.wait(lambda: self.bridge.sequence > frame)

        with patch.object(title_session, "time", clock):
            session = TitleSession(self.bridge, {"join": plan}, retire_title=self.bridge.retire,
                                   poll_interval=.005, startup_timeout=1, stall_timeout=.3, control=control)
            task = asyncio.create_task(session.run())
            self.addAsyncCleanup(self.stop, task)
            first = await self.control_offer(control)
            selected = await self.control_reply(self.send_control(control, "title-select", first, role="join"))
            self.assertTrue(selected["ok"])
            await replacement.started.wait()
            replacement.publish("waiting_for_host", wait_reason=service.NATIVE_RUNTIME_RETIRING)
            await self.wait(lambda: self.read_control(control).get("progress") == "waiting_for_host")

            # Fresh, verified waiting frames continue beyond both normal deadlines.
            for _ in range(7):
                replacement.publish("waiting_for_host", wait_reason=service.NATIVE_RUNTIME_RETIRING)
                await advance(.2)
            self.assertGreater(elapsed, 1)
            self.assertTrue(self.bridge.alive)
            self.assertFalse(replacement.cleanup.is_set())
            self.assertEqual(self.read_control(control)["progress"], "waiting_for_host")

            cancelled = await self.control_reply(self.send_control(control, "title-cancel", first))
            self.assertEqual((cancelled["state"], cancelled["attempt"]), ("accepted", selected["attempt"]))
            await replacement.cleanup.wait()
            second = await self.control_offer(control)
            self.assertNotEqual(first, second)
            self.assertEqual(self.read_control(control)["last_failure"]["code"], "start_cancelled")

            another = await self.control_reply(self.send_control(control, "title-select", second, role="join"))
            self.assertTrue(another["ok"])
            await stalled.started.wait()
            stalled.publish("waiting_for_host", wait_reason="ordinary_wait")
            await self.wait(lambda: self.read_control(control).get("progress") == "waiting_for_host")
            await advance(.2)
            stalled.publish("waiting_for_host", wait_reason="ordinary_wait")
            await advance(.2)
            await stalled.cleanup.wait()
            self.assertNotEqual(second, await self.control_offer(control))
            self.assertEqual(self.read_control(control)["last_failure"]["code"], "startup_stalled")
            self.assertTrue(self.bridge.alive)

    async def test_embedded_attempt_waits_for_the_owned_game_pid_to_accept_this_claim(self):
        child = Child("host")
        claimed = []
        accepted = asyncio.Event()
        game_pid = os.getpid() + 100

        async def start(claim):
            claimed.append(claim)
            await child.start()

        def producer(claim):
            if claimed == [claim] and accepted.is_set():
                return game_pid

        plan = SessionPlan(start, lambda: child.state, lambda _state: True, producer)
        _, task = self.supervise(host=plan)
        generation = await self.wait(self.generation)
        self.request("host", generation)
        await child.started.wait()
        self.assertEqual((claimed[0].generation, claimed[0].request_id), (generation, "a" * 32))
        child.ready()
        child.state["pid"] = game_pid
        await asyncio.sleep(.025)
        self.assertTrue(self.bridge.alive)
        child.state["pid"] = os.getpid()
        accepted.set()
        await asyncio.sleep(.025)
        self.assertTrue(self.bridge.alive)
        child.state["pid"] = game_pid
        await self.wait(lambda: self.status().get("state") == "ready")
        self.assertFalse(self.bridge.alive)
        child.finish.set()
        await task

    async def test_never_uses_prior_controller_file_and_times_out_without_progress(self):
        child = Child("host")
        child.ready()
        session = TitleSession(self.bridge, {"host": SessionPlan(child.finish.wait, lambda: child.state,
                                                                lambda state: True)},
                               retire_title=self.bridge.retire, poll_interval=.005, stall_timeout=.06)
        task = asyncio.create_task(session.run())
        self.addAsyncCleanup(self.stop, task)
        previous = await self.wait(self.generation)
        self.request("host", previous)
        await self.wait(lambda: self.generation() and self.generation() != previous)
        self.assertEqual(self.status()["last_failure"]["code"], "startup_stalled")
        self.assertTrue(self.bridge.alive)

    async def test_only_the_verified_orderly_stop_requests_a_fresh_title(self):
        child = Child("host")

        async def start():
            await child.start()
            child.publish("stopped", stop_reason="host_session_ended")
            return "host_session_ended"

        session, task = self.supervise(host=SessionPlan(start, lambda: child.state, lambda state: True))
        self.request("host", await self.wait(self.generation))
        await child.started.wait()
        child.ready()
        await self.wait(lambda: self.status().get("state") == "ready")
        self.assertFalse(session.return_to_title)
        child.finish.set()
        await task
        self.assertTrue(session.return_to_title)

    async def test_stock_title_change_cancels_child_without_retiring_the_game(self):
        child = Child("host")
        _, task = self.supervise(host=child.plan())
        previous = await self.wait(self.generation)
        self.request("host", previous)
        await child.started.wait()
        self.bridge.widget = "MainMenu_Widget_C /Engine/Transient.NewMenu"
        child.ready()
        await self.wait(lambda: self.generation() and self.generation() != previous)
        self.assertTrue(child.cleanup.is_set())
        self.assertEqual(self.status()["last_failure"]["code"], "stock_title_changed")
        self.assertTrue(self.bridge.alive)
        self.assertFalse(task.done())

    async def test_active_status_without_child_cleanup_blocks_second_launch(self):
        child = Child("host")

        async def fail():
            child.publish("starting")
            await asyncio.sleep(.02)
            raise OSError()

        _, task = self.supervise(host=SessionPlan(fail, lambda: child.state, lambda state: True))
        self.request("host", await self.wait(self.generation))
        await task
        self.assertEqual(self.status()["last_failure"]["code"], "cleanup_unverified")
        self.assertTrue(self.bridge.alive)
        self.assertFalse(self.descriptor_path.exists())

    async def test_host_plan_passes_only_bound_configuration_and_checks_public_endpoint(self):
        work, campaign = self.directory, self.directory / "campaign"
        with patch.object(service, "host_game", new_callable=AsyncMock) as launch:
            plan = host_plan(work, campaign, "127.0.0.1", 27014, headless=True, start_zone=OBSERVATORY,
                             native_events=True, native_guest=True, native_zones=True)
            await plan.start()
        launch.assert_awaited_once_with(work, campaign, "127.0.0.1", 27014, True, start_zone=OBSERVATORY,
                                        native_events=True, native_guest=True, native_zones=True)
        matching = {"endpoint": {"address": "127.0.0.1", "port": 27014}, "game": {"map": OBSERVATORY}}
        self.assertTrue(plan.ready(matching))
        self.assertFalse(plan.ready({**matching, "endpoint": {**matching["endpoint"], "port": 27015}}))

    async def test_join_plan_checks_bound_invite_again_and_requires_current_gameplay(self):
        work, profile, invitation = self.directory, self.directory / "profile", self.directory / "private.json"
        character = str(uuid.uuid4())
        invite = {"credential": "private", "character_id": character}
        with (patch.object(runtime, "staged_build", return_value="installed-build"),
              patch.object(service, "load_invite", return_value=invite) as read,
              patch.object(service, "join_game", new_callable=AsyncMock) as launch):
            plan = join_plan(work, profile, invitation, headless=True)
            await plan.start()
            launch.assert_awaited_once_with(work, profile, invitation, True, character)
            read.return_value = {**invite, "credential": "changed"}
            with self.assertRaisesRegex(ValueError, "invitation changed"):
                await plan.start()
        self.assertTrue(plan.ready({"character_id": character, "gameplay_fresh": True}))
        self.assertFalse(plan.ready({"character_id": character, "gameplay_fresh": False}))
