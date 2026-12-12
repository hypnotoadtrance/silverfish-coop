import asyncio
from functools import partial
import hashlib
import json
from pathlib import Path
from tempfile import TemporaryDirectory
import threading
import unittest
from unittest.mock import patch
import uuid

from tools.silverfish import direct_ip, link, runtime, service
from tools.silverfish.campaign import CampaignStore
from tools.silverfish.control import Control
from tools.silverfish.join_admission import CHECKPOINT_PENDING
from tools.silverfish.title_form_model import GuestCharacter
from tools.silverfish.title_join_forms import JoinForms
from tools.silverfish.title_join_settings import TitleJoinSettings


class DirectIPCampaignSwitchTests(unittest.IsolatedAsyncioTestCase):
    async def test_enrollment_and_parallel_character_writes_keep_admitted_heartbeats_live(self):
        work = Path(self.enterContext(TemporaryDirectory())).resolve()
        store = self.enterContext(CampaignStore(work / "campaign"))
        control = self.enterContext(Control(work / "run", resident=True))
        identity = link.make_server_identity()
        build, protocol = "a" * 64, service.PROTOCOL
        host = service.Host(store, control, build, identity, "127.0.0.1", 0, False, None,
                            native_backend=None, native_events=False, native_guest=False)
        host.last_game = {"state": "hosting", "map": runtime.MAP}
        enrollment = direct_ip.Enrollment(store, identity, build, protocol, {}, "")
        admit = partial(host.admit_link, direct_enrollment=enrollment)
        server = await link.start_host("127.0.0.1", 0, "127.0.0.1", runtime.spare_udp_port(), identity, admit,
                                       host.disconnected, on_request=host.guest_request, enroll=enrollment)
        self.addAsyncCleanup(server.close)

        async def connect(request, *, catalog=False):
            guest = await link.start_client(catalog_only=catalog)
            self.addAsyncCleanup(guest.close)
            admission = await guest.connect(*server.address, identity.certificate_pem,
                                            dict(request, game_build=build, protocol_version=protocol))
            self.assertTrue(admission["accepted"], admission)
            return guest

        active = await connect(store.issue_invitation("Admitted", "Scout"))
        loop = asyncio.get_running_loop()
        event_loop_thread = threading.get_ident()
        writer_started = asyncio.Event()
        release_writer = threading.Event()
        write = store._write
        revision = store.revision
        paused = {revision + 1, revision + 3}

        def pause_publication(path, body):
            if path == store.path and json.loads(body)["revision"] in paused:
                self.assertNotEqual(threading.get_ident(), event_loop_thread)
                loop.call_soon_threadsafe(writer_started.set)
                if not release_writer.wait(5):
                    raise TimeoutError("Fixture did not release the campaign writer")
            write(path, body)

        async def verify_responsive(expected_revision):
            await asyncio.wait_for(writer_started.wait(), 2)
            acknowledged = active.statistics()["keepalive_probes_acked"]
            async with asyncio.timeout(2):
                while active.statistics()["keepalive_probes_acked"] <= acknowledged:
                    await asyncio.sleep(.02)
            self.assertEqual(store.status()["revision"], expected_revision)

        async def enroll(profile):
            connected = await direct_ip.connect(work / profile, *server.address, "", build, protocol)
            request = {field: connected.details[field] for field in ("guest_id", "credential")}
            return request, await connect(dict(request, catalog=True), catalog=True)

        with patch.object(store, "_write", side_effect=pause_publication):
            first_enrollment = asyncio.create_task(enroll("first"))
            try:
                await verify_responsive(revision)
            finally:
                release_writer.set()
                first_identity, first = await first_enrollment
            second_identity, second = await enroll("second")
            writer_started.clear()
            release_writer.clear()
            creators = [
                asyncio.create_task(guest.request(
                    {"action": "create-character", "operation_id": token, "name": name}
                ))
                for guest, token, name in ((first, "a" * 32, "First"), (second, "b" * 32, "Second"))
            ]
            try:
                await verify_responsive(revision + 2)
                self.assertEqual(store.list_characters(**first_identity), [])
                self.assertEqual(store.list_characters(**second_identity), [])
            finally:
                release_writer.set()
                first_result, second_result = await asyncio.gather(*creators)
        self.assertEqual(store.revision, revision + 4)
        self.assertEqual(first_result["character"]["name"], "First")
        self.assertEqual(second_result["character"]["name"], "Second")
        reopened = CampaignStore.read_existing(store.directory)
        for guest, result in ((first_identity, first_result), (second_identity, second_result)):
            character = reopened["characters"][result["character"]["character_id"]]
            self.assertEqual(character["guest_id"], guest["guest_id"])

    async def test_direct_enrollment_waits_for_save_using_the_same_guest_identity(self):
        work = Path(self.enterContext(TemporaryDirectory())).resolve()
        store = self.enterContext(CampaignStore(work / "campaign"))
        identity = link.make_server_identity()
        build, protocol = "a" * 64, service.PROTOCOL
        enrollment = direct_ip.Enrollment(store, identity, build, protocol, {}, "Lobby password")
        original_revision = store.revision
        writer_started, pending = asyncio.Event(), asyncio.Event()
        release_writer = threading.Event()
        loop = asyncio.get_running_loop()
        write_candidate = store._checkpoint_candidate
        enrollment_attempts = []

        def hold_checkpoint(*args, **kwargs):
            loop.call_soon_threadsafe(writer_started.set)
            if not release_writer.wait(8):
                raise TimeoutError("Fixture did not release the campaign writer")
            return write_candidate(*args, **kwargs)

        async def enroll(request, address):
            reply = await enrollment(request, address)
            if request["direct"] == "enroll":
                enrollment_attempts.append((request["guest_id"], request["credential"]))
                if reply == {"accepted": False, "reason": CHECKPOINT_PENDING}:
                    pending.set()
            return reply

        server = await link.start_host("127.0.0.1", 0, "127.0.0.1", runtime.spare_udp_port(), identity,
                                       lambda _: {"accepted": False}, enroll=enroll)
        self.addAsyncCleanup(server.close)
        with patch.object(store, "_checkpoint_candidate", hold_checkpoint):
            checkpoint = asyncio.create_task(store.checkpoint_async({}, {}))
            connect = None
            try:
                await asyncio.wait_for(writer_started.wait(), 2)
                connect = asyncio.create_task(direct_ip.connect(
                    work / "guest", *server.address, "Lobby password", build, protocol))
                await asyncio.wait_for(pending.wait(), 2)
                guest, _ = enrollment_attempts[0]
                self.assertFalse(enrollment.authorized(guest))
            finally:
                release_writer.set()
                await checkpoint
                if connect is not None:
                    connected = await asyncio.wait_for(connect, 3)

        self.assertEqual(len(enrollment_attempts), 2)
        self.assertEqual(enrollment_attempts[0], enrollment_attempts[1])
        self.assertEqual(connected.details["guest_id"], guest)
        self.assertTrue(enrollment.authorized(guest))
        self.assertEqual(store.status()["guest_count"], 1)
        self.assertEqual(store.revision, original_revision + 2)

    async def test_finished_editor_draft_survives_rehosting_the_same_direct_ip_campaign(self):
        work = Path(self.enterContext(TemporaryDirectory())).resolve()
        mailbox = work / "title"
        mailbox.mkdir()
        identity = link.make_server_identity()
        build = "a" * 64
        self.enterContext(patch.object(service, "staged_build", return_value=build))
        original = self.enterContext(CampaignStore(work / "original"))
        different = self.enterContext(CampaignStore(work / "different"))
        attempt = "c" * 32
        accepted_attempts = []

        async def serve(store, name, *, stopping_on_create=False):
            control = self.enterContext(Control(work / name, resident=True))
            host = service.Host(store, control, build, identity, "127.0.0.1", 0, False, None,
                                native_backend=None, native_events=False, native_guest=False)
            enrollment = direct_ip.Enrollment(store, identity, build, service.PROTOCOL, {}, "")

            async def request(guest_id, body):
                if body["action"] == "create-character":
                    if stopping_on_create:
                        return {"ok": False, "error": "host_stopping"}
                    accepted_attempts.append(body["operation_id"])
                result = host.guest_request(guest_id, body)
                return await result if body["action"] == "create-character" else result

            listener = await link.start_host("127.0.0.1", 0, "127.0.0.1", runtime.spare_udp_port(),
                                             identity, host.admit, host.disconnected,
                                             on_request=request, enroll=enrollment)
            self.addAsyncCleanup(listener.close)
            return listener

        settings = TitleJoinSettings(work, mailbox, direct_profile=mailbox, native_title=True, timeout=3)
        generation = "b" * 32
        forms = JoinForms(settings, lambda: generation)
        self.addAsyncCleanup(settings.close)
        self.addAsyncCleanup(forms.close)

        async def connect(listener):
            await forms.open("join")
            host, port = listener.address
            page = await forms.handle("connect", {"address": host, "port": str(port)})
            if page.name == "join-trust":
                page = await forms.handle("trust", {})
            self.assertEqual(page.name, "join-catalogue")
            return page

        first = await serve(original, "first-worker", stopping_on_create=True)
        await connect(first)
        await forms.handle("new-character", {})
        generation = "d" * 32
        capture = GuestCharacter("Long editor draft", "-|-|-|-|-|-|0.12500,0.50000,0.25000,1.00000|-|-|3",
                                 "kit0|-|1.0000|-|-|-||-")
        self.assertEqual((await forms.resume_creator(generation, attempt, capture)).focus, "retry-create")
        await first.close()

        other = await serve(different, "other-worker")
        unrelated = await connect(other)
        self.assertNotIn("retry-create", {choice.key for choice in unrelated.choices})
        await other.close()
        rehosted = await serve(original, "replacement-worker")
        matching = await connect(rehosted)
        self.assertEqual(matching.focus, "retry-create")
        created = await forms.handle("retry-create", {})
        self.assertEqual(accepted_attempts, [attempt])
        self.assertEqual([choice.label for choice in created.choices].count(capture.name), 1)
        character, = original.status()["characters"]
        self.assertEqual(created.focus, "character-" + character["character_id"])
        self.assertEqual(character["state"]["creator_appearance"], capture.appearance)
        self.assertEqual(character["state"]["creator_profile"], capture.profile)

    async def test_retry_after_lost_enrollment_reply_preserves_guest_and_save_revision(self):
        work = Path(self.enterContext(TemporaryDirectory())).resolve()
        store = self.enterContext(CampaignStore(work / "campaign"))
        identity = link.make_server_identity()
        build, protocol = "a" * 64, 2
        fingerprint = hashlib.sha256(identity.certificate_pem.encode("ascii")).hexdigest()
        enrollment = direct_ip.Enrollment(store, identity, build, protocol, {}, "")
        server = await link.start_host("127.0.0.1", 0, "127.0.0.1", runtime.spare_udp_port(), identity,
                                       lambda _: {"accepted": False}, enroll=enrollment)
        self.addAsyncCleanup(server.close)
        replies = []
        send_admission = link._HostProtocol.send_admission

        def lose_first_enrollment_reply(peer, payload):
            if "features" in link._decode(payload):
                replies.append(store.status()["revision"])
                if len(replies) == 1:
                    return
            send_admission(peer, payload)

        with (patch.object(link._HostProtocol, "send_admission", lose_first_enrollment_reply),
              patch.object(link, "_DIRECT_REQUEST_TIMEOUT", 1.5)):
            connected = await direct_ip.connect(work / "guest", *server.address, "", build, protocol,
                                                verified_fingerprint=fingerprint)

        self.assertEqual(store.status()["guest_count"], 1)
        self.assertEqual(replies, [store.status()["revision"]] * 2)
        self.assertTrue(enrollment.authorized(connected.details["guest_id"]))

    async def test_same_endpoint_keeps_host_identity_and_separate_campaign_rosters(self):
        work = Path(self.enterContext(TemporaryDirectory())).resolve()
        profile = work / "guest"
        first, second = (work / "campaigns" / name for name in ("one", "two"))
        build, protocol = "a" * 64, 2
        port = runtime.spare_udp_port()
        address = "127.0.0.1"

        async def connect(store, identity, *, required_password="", password="", **options):
            enrollment = direct_ip.Enrollment(store, identity, build, protocol, {}, required_password)
            listener = await link.start_host(address, port, address, runtime.spare_udp_port(), identity,
                                             lambda _: {"accepted": False}, enroll=enrollment)
            try:
                return await direct_ip.connect(profile, address, port, password, build, protocol, **options)
            finally:
                await listener.close()

        with CampaignStore(first / "save") as store:
            first_identity = direct_ip.resident_host_identity(work, first)
            with self.assertRaises(direct_ip.HostTrustRequired) as prompt:
                await connect(store, first_identity, require_trust=True)
            self.assertFalse(prompt.exception.changed)
            self.assertEqual(store.status()["guest_count"], 0)
            with self.assertRaisesRegex(direct_ip.Refused, "requires a Direct IP password"):
                await connect(store, first_identity, required_password="Private lobby", require_trust=True,
                              verified_fingerprint=prompt.exception.fingerprint)
            self.assertEqual(store.status()["guest_count"], 0)
            existing = await connect(store, first_identity, password="Private lobby", required_password="Private lobby",
                                     require_trust=True)
            store.create_linked_character(existing.details["guest_id"], "Scout", uuid.uuid4().hex)
        with CampaignStore(second / "save") as store:
            identity = direct_ip.resident_host_identity(work, second)
            self.assertEqual(identity.certificate_pem, first_identity.certificate_pem)
            first.rename(work / "old-campaign")
            identity = direct_ip.resident_host_identity(work, second)
            guest = await connect(store, identity, require_trust=True)
            self.assertNotEqual(guest.details["guest_id"], existing.details["guest_id"])
            self.assertEqual(store.linked_character_catalog(guest.details["guest_id"]), [])

            replacement = link.make_server_identity()
            with self.assertRaisesRegex(direct_ip.Refused, "different host identity"):
                await connect(store, replacement)
            with self.assertRaises(direct_ip.HostTrustRequired) as prompt:
                await connect(store, replacement, require_trust=True, password="Secret")
            self.assertTrue(prompt.exception.changed)
            self.assertEqual(store.status()["guest_count"], 1)
            with self.assertRaisesRegex(direct_ip.Refused, "fingerprint does not match"):
                await connect(store, replacement, verified_fingerprint="0" * 64)
            fingerprint = hashlib.sha256(replacement.certificate_pem.encode("ascii")).hexdigest()
            verified = await connect(store, replacement, verified_fingerprint=fingerprint)
            self.assertEqual((await connect(store, replacement)).details["guest_id"], verified.details["guest_id"])
