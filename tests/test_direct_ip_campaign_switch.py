import hashlib
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch
import uuid

from tools.silverfish import direct_ip, link, runtime
from tools.silverfish.campaign import CampaignStore


class DirectIPCampaignSwitchTests(unittest.IsolatedAsyncioTestCase):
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
