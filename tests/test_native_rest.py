from types import SimpleNamespace
from unittest import IsolatedAsyncioTestCase
from unittest.mock import AsyncMock, Mock, patch

from tools.silverfish import native_rest, party
from tools.silverfish.local_bridge import LocalCommandNotSubmitted
from tools.silverfish.travel import OBSERVATORY


class NativeRestTests(IsolatedAsyncioTestCase):
    def setUp(self):
        level, bed, actor = native_rest.site(OBSERVATORY)
        campaign = party.new_party()
        party.add_player(campaign, "host")
        self.host = SimpleNamespace(
            party=campaign, last_game={"map": OBSERVATORY, "state": "hosting", "pawns": {"local": {"name": "host-pawn"}}},
            last_seen=1.0, native_zones=True, native_profile=object(), allowed_maps={OBSERVATORY},
            resident_native_host=True, stopping=False, transitioning=False, native_checkpoint_unsafe=False,
            item_travel_pending=lambda: False, world_flush_supported=False, checkpoint_native=AsyncMock(return_value=8),
            control=SimpleNamespace(event=Mock()),
        )
        self.proof = {"map": OBSERVATORY, "pawn": "host-pawn", "actor": actor, "bed": bed, "level": level,
                      "location": [1, 2, 3], "eligible": True, "hours": 2, "before": 14400, "after": 21600}
        self.operation = "a" * 32
        self.enterContext(patch.object(native_rest.native_host_dig_live, "checkpoint_pending", return_value=False))

    async def test_lost_rest_reply_reuses_stock_selection_and_saves_once(self):
        bridge = SimpleNamespace(command=AsyncMock(side_effect=[self.proof, TimeoutError(), self.proof]))
        first = await native_rest.perform(self.host, bridge, self.operation, 2, sequence=9)
        replay = await native_rest.perform(self.host, bridge, self.operation, 2, sequence=9)
        self.assertEqual(first, replay)
        _, apply, retry = bridge.command.await_args_list
        self.assertEqual(apply.args, retry.args)
        self.assertEqual(retry.args[-3:], ("9", "2", "0"))
        self.host.checkpoint_native.assert_awaited_once()
        self.assertFalse(self.host.native_checkpoint_unsafe)

    async def test_unsubmitted_rest_clears_save_guard_and_leaves_session_running(self):
        bridge = SimpleNamespace(command=AsyncMock(side_effect=[
            self.proof, LocalCommandNotSubmitted(), LocalCommandNotSubmitted(),
        ]))
        with self.assertRaisesRegex(native_rest.RestRefused, "native_rest_bridge_busy"):
            await native_rest.perform(self.host, bridge, self.operation, 2, sequence=9)
        self.host.checkpoint_native.assert_not_awaited()
        self.assertFalse(self.host.native_checkpoint_unsafe)
        self.assertFalse(self.host.stopping)
