from dataclasses import replace
import random
import unittest
import zlib

from tools.silverfish import link


def frames(packet_id, payload, *, compressed=False):
    flag = link._COMPRESSED_FRAGMENT if compressed else 0
    for index, offset in enumerate(range(0, len(payload), link._FRAGMENT_SIZE)):
        yield link._FRAGMENT_HEADER.pack(packet_id, len(payload), index | flag) + payload[
            offset:offset + link._FRAGMENT_SIZE]


@unittest.skipUnless(link._native_game_datagram, "Requires the compiled embedded worker codec")
class NativeGameDatagramTests(unittest.TestCase):
    codec = link._native_game_datagram

    def compare(self, trace):
        python_stats = link._TransportStatistics()
        native_stats = link._TransportStatistics()
        native = self.codec.open_receiver()
        self.assertIsNotNone(native)
        pure = link._Reassembler(python_stats)
        accelerated = link._Reassembler(native_stats, native)
        for step, (time, frame) in enumerate(trace):
            self.assertEqual(accelerated.receive(frame, time), pure.receive(frame, time), step)
            self.assertEqual(native_stats.game_fragments_received_native, step + 1)
            self.assertEqual(replace(native_stats, game_fragments_received_native=0), python_stats, step)
        return native_stats

    def test_loss_duplicates_expiry_and_capacity_match_the_worker(self):
        rng = random.Random(83)
        trace = []
        payload = rng.randbytes(link._MAX_GAME_PACKET)
        packets = list(frames(7, payload))
        trace.extend((0., frame) for frame in reversed(packets))
        fragments = list(frames(8, payload[:3000]))
        duplicate = fragments[0][:-1] + b"d"
        trace.extend((.1, frame) for frame in (fragments[0], duplicate, fragments[2], fragments[1]))
        trace.extend((.2, list(frames(i, payload[:2048]))[0]) for i in range(100, 133))
        trace.append((.22, list(frames(100, payload[:2049]))[0]))
        # A complete short packet also expires pending long packets. The exact boundary is still live.
        trace.append((1.2, next(frames(400, b"edge"))))
        trace.append((1.201, next(frames(401, b"expire"))))
        trace.extend((2., frame) for frame in (b"", b"short", link._FRAGMENT_HEADER.pack(0, 0, 0) + b"x",
                                               link._FRAGMENT_HEADER.pack(0, 65535, 1) + b"x" * 1024))
        good = zlib.compress(payload[:4075])
        trace.extend((3., frame) for frame in frames(500, good, compressed=True))
        for invalid in (good + b"extra", zlib.compress(b"x" * (link._MAX_GAME_PACKET + 1)), b"bad zlib"):
            trace.extend((4., frame) for frame in frames(501, invalid, compressed=True))
        stats = self.compare(trace)
        self.assertEqual(stats.reassembly_max_pending_packets, link._MAX_ASSEMBLIES)
        self.assertEqual(stats.reassembly_expired_packets, link._MAX_ASSEMBLIES)
        self.assertEqual(stats.game_packets_reassembled, 5)

    def test_outgoing_wire_frames_match_at_fragment_and_packet_boundaries(self):
        rng = random.Random(14)
        for packet_id in (0, 1, 2**32 - 1):
            for size in (1, 17, 1023, 1024, 1025, 2048, 2049, link._MAX_GAME_PACKET):
                data = rng.randbytes(size)
                for flag in (0, link._COMPRESSED_FRAGMENT):
                    self.assertEqual(self.codec.fragment(packet_id, data, flag),
                                     tuple(frames(packet_id, data, compressed=bool(flag))))

    def test_independent_connections_keep_distinct_packet_id_scopes(self):
        first = self.codec.open_receiver()
        second = self.codec.open_receiver()
        self.assertIsNotNone(first)
        self.assertIsNotNone(second)
        one = link._Reassembler(link._TransportStatistics(), first)
        two = link._Reassembler(link._TransportStatistics(), second)
        left = b"a" * 1025
        right = b"b" * 1025
        begin_left, end_left = frames(0, left)
        begin_right, end_right = frames(0, right)
        self.assertIsNone(one.receive(begin_left, 0.))
        self.assertIsNone(two.receive(begin_right, 0.))
        self.assertEqual(two.receive(end_right, 0.), right)
        self.assertEqual(one.receive(end_left, 0.), left)
