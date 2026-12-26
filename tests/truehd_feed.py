# SPDX-License-Identifier: Apache-2.0
"""Installed or build-tree C and Python hosts consuming authored, fragmented TrueHD."""
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

from python_wrapper_tests import concatenate, polar_outputs, preload_sanitizer
from truehd_containers import access_units, mp4
from truehd_fragmented import fragment, initialization
from truehd_matrix import rate_vector
from truehd_render import LAYOUTS
from truehd_render_clock import reference, stream


class Host(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.raw = stream(4 * 40)
        a, b, c, d = cls.units = access_units(cls.raw)
        cls.init = initialization(mp4((cls.units, 10000, None, 0)))
        cls.first = fragment(1, (1, 0, [a[:1]]), default_duration=8)
        cls.second = fragment(2, (1, 8, [a[1:] + b, c, d]), durations=[8, 9, 8])
        cls.whole = fragment(1, (1, 0, cls.units), durations=[8, 8, 9, 8])

    def test_c_consumer(self):
        with tempfile.TemporaryDirectory() as root:
            for filename, data in [("init.mp4", self.init), ("first.m4s", self.first),
                                   ("second.m4s", self.second), ("reference.thd", self.raw)]:
                (Path(root) / filename).write_bytes(data)
            subprocess.run([host], cwd=root, check=True)

    def test_native_clocks_and_staged_retry(self):
        start = (1 << 32) + 100
        for code in (0, 1, 2, 8, 9, 10):
            frames = 40 << (code & 7)
            rate = (44100 if code & 8 else 48000) << (code & 7)
            raw, _ = rate_vector(code, frames)
            units = access_units(raw)
            init = initialization(mp4((units, rate, None, 0), rate=rate))
            media = fragment(1, (1, start, units), default_duration=frames)
            with self.subTest(rate=rate), library.truehd_feed(init, track_id=1) as feed:
                self.assertEqual((feed.format.sample_rate, feed.format.frames_per_au), (rate, frames))
                feed.schedule(1)
                feed.finish()
                first = feed.next_request()
                with self.assertRaises(ooa.Error) as short:
                    feed.deliver(first.ticket, media[:-1])
                self.assertEqual(short.exception.diagnostic["attempts_left"], 2)
                retry = feed.next_request()
                self.assertEqual(retry.attempt, 2)
                feed.deliver(retry.ticket, media)
                result = list(iter(feed.next_unit, None))
                self.assertEqual([u.decode_time for u in result], [start, start + frames])
                self.assertEqual(b"".join(u.data for u in result), raw)
                self.assertTrue(feed.finished)

    def test_one_slot_window_through_continuations(self):
        a, b, c, d = self.units
        chunks = [fragment(1, (1, 0, [a[:1]]), default_duration=2),
                  fragment(2, (1, 2, [a[1:8]]), default_duration=3),
                  fragment(3, (1, 5, [a[8:], b, c, d]), durations=[3, 8, 9, 8])]
        with library.truehd_feed(self.init, window=1) as feed:
            for number, part in enumerate(chunks):
                feed.schedule(number)
                request = feed.next_request()
                self.assertEqual(request.segment, number)
                feed.deliver(request.ticket, part)
                if number < 2:
                    self.assertIsNone(feed.next_unit())
                    with self.assertRaises(ooa.Error):
                        feed.schedule(number)
            feed.finish()
            result = list(iter(feed.next_unit, None))
            self.assertTrue(feed.finished)
            self.assertEqual([u.data for u in result], self.units)
            self.assertEqual([u.decode_time for u in result], [0, 8, 16, 25])
            self.assertEqual([u.segment for u in result], [0, 2, 2, 2])

    def test_reorder_and_stretch(self):
        with library.truehd_feed(self.init, window=2) as feed:
            self.assertEqual((feed.format.track_id, feed.format.timescale, feed.format.sample_rate), (1, 10000, 48000))
            key = (1 << 64) - 1
            feed.schedule(key)
            feed.schedule(7)
            feed.schedule(8, discontinuity=True)
            feed.finish()
            first, second = feed.next_request(), feed.next_request()
            self.assertIsNone(feed.next_request())
            feed.deliver(second.ticket, self.second)
            self.assertEqual(feed.deliver(second.ticket, self.second), "duplicate")
            self.assertIsNone(feed.next_unit())
            self.assertFalse(feed.finished)
            feed.deliver(first.ticket, self.first[:5], final=False)
            feed.deliver(first.ticket, memoryview(self.first)[5:], final=True)
            events = list(iter(feed.next_unit, None))
            self.assertFalse(feed.finished)
            self.assertEqual([u.decode_time for u in events], [0, 8, 16, 25])
            self.assertEqual([u.duration for u in events], [8, 8, 9, 8])
            self.assertEqual([u.segment for u in events], [key, 7, 7, 7])
            self.assertEqual(events[0].segment_offset, len(self.first) - 1)
            feed.deliver(feed.next_request().ticket, self.whole)
            replay = list(iter(feed.next_unit, None))
            self.assertTrue(feed.finished)
            self.assertEqual([u.stretch for u in replay], [1] * 4)
            self.assertEqual([u.stretch_start for u in replay], [True, False, False, False])
        self.assertEqual([u.data for u in events], list(self.units))
        self.assertEqual([u.data for u in replay], list(self.units))
        with self.assertRaises(ooa.ClosedError):
            feed.next_request()

    def test_schedule_keys_follow_the_pending_suffix(self):
        key = (1 << 64) - 1
        with library.truehd_feed(self.init, window=2) as feed:
            for number in (key, 8, 0, 5):
                feed.schedule(number)
            # Key 0 is already reserved beyond the request window.
            with self.assertRaises(ooa.Error) as duplicate:
                feed.schedule(0)
            self.assertEqual(duplicate.exception.status_name, "invalid_state")
            first, removed = feed.next_request(), feed.next_request()
            feed.drop_from(8)
            self.assertEqual(feed.deliver(removed.ticket, self.whole), "stale")
            feed.schedule(5)
            feed.schedule(0)
            feed.deliver(first.ticket, self.first)
            self.assertIsNone(feed.next_unit())
            # The prefix left the window but still owns the incomplete AU.
            with self.assertRaises(ooa.Error):
                feed.schedule(key)
            feed.drop_from(key)
            for number in (0, 5, key):
                feed.schedule(number, discontinuity=True)
                request = feed.next_request()
                self.assertEqual(request.segment, number)
                feed.deliver(request.ticket, self.whole)
                self.assertEqual(b"".join(u.data for u in iter(feed.next_unit, None)), self.raw)
            # A fully drained number is available to the next stretch.
            feed.schedule(0, discontinuity=True)
            feed.finish()
            feed.deliver(feed.next_request().ticket, self.whole)
            self.assertEqual([u.stretch for u in iter(feed.next_unit, None)], [3] * len(self.units))
            self.assertTrue(feed.finished)


    def test_pcm_native_rates_and_partial_input(self):
        for code in (0, 1, 2, 8, 9, 10):
            size = 40 << (code & 7)
            rate = (44100 if code & 8 else 48000) << (code & 7)
            raw, reference = rate_vector(code, size)
            with self.subTest(rate=rate), library.truehd_reader(presentation="six", native_rates=True) as reader:
                self.assertEqual(reader.push(raw[:1]), (1, None))
                with reader.clone(21) as copy:
                    blocks = list(reader.decode(raw[i:i+1] for i in range(1, len(raw))))
                    cloned = list(copy.decode([raw[1:]]))
                self.assertEqual([b.frames for b in blocks], [size, 1])
                self.assertEqual([b.epoch for b in cloned], [21, 21])
                self.assertEqual([b.planes for b in blocks], [b.planes for b in cloned])
                self.assertEqual(blocks[0].sample_rate, rate)
                self.assertEqual(blocks[0].roles, (0, 1, 2, 3, 4, 5))
                self.assertEqual([b.presentation for b in blocks], ["six", "six"])
                actual = [tuple(v * 2**23 for v in row) for b in blocks for row in zip(*b.planes)]
                self.assertEqual(actual, reference)

    def test_signal_metadata_and_error_reset(self):
        from truehd_render import timeline
        raw = timeline()
        with library.truehd_reader(presentation="fourth", epoch=15) as reader:
            with self.assertRaises(ooa.Error) as failed:
                list(reader.decode([raw[:-1]]))
            self.assertEqual(failed.exception.status_name, "truncated")
            self.assertEqual(failed.exception.diagnostic["epoch"], 15)
            reader.reset()
            blocks = list(reader.decode([raw]))
        self.assertEqual(sum(b.frames for b in blocks), 353)
        first = blocks[0]
        self.assertEqual(first.epoch, 16)
        self.assertEqual(first.roles, ())
        self.assertEqual([s.kind for s in first.slots], [2, 4, 4])
        self.assertEqual([s.dynamic_ordinal for s in first.slots[1:]], [0, 1])
        self.assertTrue(first.oamd)
        self.assertEqual(first.sample_offset, 7)
        self.assertEqual([plane[0] for plane in first.planes], [0.125, -0.1875, 0.0625])
        with self.assertRaises(ooa.ClosedError):
            reader.push(raw)

    def test_custom_output_clone_and_feed(self):
        from ooa import render
        if not hasattr(render, "POLAR_PROFILE"):
            self.skipTest("installed Python package predates physical file and TrueHD targets")
        if not library.capabilities()["truehd_render"]:
            self.skipTest("requires TrueHD object rendering")
        speakers = polar_outputs(ooa.Speaker)
        if "ooa-polar-v1" not in library.capability_report()["truehd_render_profiles"] or library.abi < (1, 107):
            with self.assertRaises(ooa.CapabilityError):
                library.truehd_reader(layout=speakers)
            return

        # The independent clock model includes the LFE and the two snapped
        # objects, with a direction swap partway through the last ramp.
        raw = stream(2040)
        supplied = list(speakers)
        with library.truehd_reader(layout=supplied, epoch=5) as reader:
            supplied.clear()
            self.assertEqual(reader.layout, speakers)
            iterator = reader.decode([raw])
            first = next(iterator)
            with reader.clone(6) as branch:
                blocks = [first, *iterator]
                cloned = list(branch.decode([]))
                self.assertEqual(branch.layout, speakers)
            self.assertEqual([b.planes for b in cloned], [b.planes for b in blocks[1:]])
            self.assertTrue(cloned and all(b.layout == speakers and b.epoch == 6 for b in cloned))
            reader.reset()
            with library.truehd_feed(self.init) as feed:
                feed.schedule(1)
                feed.finish()
                feed.deliver(feed.next_request().ticket, self.whole)
                feed_blocks = list(reader.decode_feed(feed))
        self.assertEqual([b.planes for b in feed_blocks], [b.planes for b in blocks[:4]])
        for b in blocks + feed_blocks:
            self.assertEqual((b.layout, b.roles), (speakers, tuple(s.role for s in speakers)))
        pcm = concatenate(blocks)
        self.assertEqual((len(pcm), len(pcm[0])), (64, 2040))
        self.assertEqual([i for i, p in enumerate(pcm) if any(p)], [61, 62, 63])
        for i, (low, left, right) in enumerate(zip(*pcm[-3:])):
            row = reference(i)
            self.assertLess(max(abs(low - row[3]), abs(left - row[0]), abs(right - row[1])), 1e-7, i)
        with library.truehd_reader(layout=speakers[::-1], native_profile="ooa-polar-v1") as reader:
            reverse = concatenate(reader.decode([raw[:1], raw[1:]]))
        self.assertEqual(reverse, pcm[::-1])

    def test_feed_pcm_matches_raw(self):
        capabilities = library.capabilities()
        layouts = [None]
        if capabilities["truehd_render"]:
            layouts.extend(LAYOUTS)
        if capabilities["truehd_binaural"]:
            layouts.append("binaural")
        for layout in layouts:
            with self.subTest(layout=layout), library.truehd_feed(self.init) as feed, \
                    library.truehd_reader(presentation="fourth", layout=layout) as reader:
                reference = list(reader.decode([self.raw]))
                reader.reset(epoch=23)
                feed.schedule(4)
                feed.schedule(9)
                feed.finish()
                feed.deliver(feed.next_request().ticket, self.first)
                self.assertEqual(list(reader.decode_feed(feed)), [])
                feed.deliver(feed.next_request().ticket, self.second)
                blocks = list(reader.decode_feed(feed))
                self.assertEqual(list(reader.decode_feed(feed)), [])
            self.assertEqual(len(blocks), len(reference))
            for b, r in zip(blocks, reference):
                self.assertEqual((b.epoch, b.layout, b.channels), (23, layout, r.channels))
                self.assertEqual((b.output_sample, b.delay_samples, b.roles), (r.output_sample, r.delay_samples, r.roles))
                self.assertEqual(b.planes, r.planes)
            self.assertEqual([b.origin.segment for b in blocks if b.origin], [4, 9, 9, 9])
            self.assertEqual(blocks[0].origin.timescale, 10000)
            self.assertEqual(blocks[0].origin.segment_offset, len(self.first) - 1)
            self.assertEqual(blocks[-1].filter_tail, layout == "binaural")
            if layout == "binaural":
                self.assertTrue(blocks[-1].frames > 0)
                self.assertIsNone(blocks[-1].origin)
                self.assertIsNone(blocks[-1].source_byte_offset)
            elif layout:
                self.assertEqual(blocks[0].channels, len(LAYOUTS[layout].split()))
                self.assertTrue(any(any(plane) for b in blocks for plane in b.planes))

    def test_duration_across_deliveries(self):
        from truehd_render import timeline
        if not library.capabilities()["truehd_render"]:
            self.skipTest("requires TrueHD object rendering")
        # The payload in AU 2 ends at 353. A split following AU spans
        # deliveries. Only the end of the continuous stream closes the clock.
        units = access_units(timeline(second_duration=266))
        init = initialization(mp4((units, 48000, None, 0)))
        first = fragment(1, (1, 0, [*units[:3], units[3][:1]]))
        rest = fragment(2, (1, 160, [units[3][1:] + units[4], *units[5:]]))
        with library.truehd_reader(layout="5.1") as reader, library.truehd_feed(init) as feed:
            reference = concatenate(reader.decode([timeline()]))
            reader.reset()
            feed.schedule(1)
            feed.schedule(2)
            feed.finish()
            feed.deliver(feed.next_request().ticket, first)
            blocks = list(reader.decode_feed(feed))
            self.assertEqual(sum(b.frames for b in blocks), 120)
            with reader.clone(5) as branch:
                with self.assertRaises(ooa.Error) as early:
                    branch.finish()
                self.assertEqual(early.exception.status_name, "unsupported")
                branch.reset()
                self.assertEqual(concatenate(branch.decode([timeline()])), reference)
            feed.deliver(feed.next_request().ticket, rest)
            blocks.extend(reader.decode_feed(feed))
            self.assertEqual(concatenate(blocks), reference)

    def test_resume_across_restart(self):
        earbuds = library.capabilities()["truehd_binaural"]
        layout = "binaural" if earbuds else None
        with library.truehd_feed(self.init) as feed, \
                library.truehd_reader(presentation="fourth", layout=layout, epoch=37, cloneable=earbuds) as reader:
            for i in range(2):
                feed.schedule(i, discontinuity=i > 0)
                feed.deliver(feed.next_request().ticket, self.whole)
            feed.finish()
            it = reader.decode_feed(feed)
            first = [next(it) for _ in self.units]
            if earbuds:
                first.append(next(it))
                self.assertTrue(first[-1].filter_tail)
            it.close()
            second = list(reader.decode_feed(feed))
            self.assertEqual([b.epoch for b in second], [38] * len(first))
            self.assertEqual([b.planes for b in second], [b.planes for b in first])
            self.assertEqual(second[0].origin.stretch, 1)
            self.assertTrue(feed.finished)

    def test_play_feed_filter_delay_and_restart(self):
        if not library.capabilities()["truehd_render"]:
            with self.assertRaises(ooa.CapabilityError):
                library.truehd_reader(layout="5.1")
            return
        from array import array
        # A four-AU stretch is shorter than the binaural delay; the following
        # stretch crosses it. Neither length is a multiple of the filter partition.
        long_raw = stream(79 * 40)
        long_units = access_units(long_raw)
        long_part = fragment(1, (1, 0, long_units), default_duration=40)
        init = initialization(mp4((long_units, 48000, None, 0)))
        short = fragment(1, (1, 0, self.units), default_duration=40)
        layouts = ["5.1", "7.1.4"]
        if library.capabilities()["truehd_binaural"]:
            layouts.append("binaural")
        for layout in layouts:
            with self.subTest(layout=layout), library.truehd_feed(init) as feed, \
                    library.truehd_reader(layout=layout) as reader:
                feed.schedule(1)
                feed.schedule(2, discontinuity=True)
                feed.finish()
                feed.deliver(feed.next_request().ticket, short)
                blocks = list(reader.play_feed(feed))
                self.assertFalse(feed.finished)
                feed.deliver(feed.next_request().ticket, long_part)
                it = reader.play_feed(feed)
                blocks.append(next(it))
                with self.assertRaises(RuntimeError):
                    next(reader.play_feed(feed))
                it.close()
                blocks.extend(reader.play_feed(feed))
                self.assertTrue(feed.finished)
                self.assertEqual(list(reader.play_feed(feed)), [])
                position = 0
                planes = [array("f") for _ in blocks[0].planes]
                for b in blocks:
                    self.assertEqual(b.start_sample, position)
                    self.assertGreater(b.sample_count, 0)
                    for dst, plane in zip(planes, b.planes):
                        dst.extend(plane)
                    position += b.sample_count
                self.assertEqual(position, (4 + 79) * 40)
                expected = [array("f") for _ in planes]
                for raw in (self.raw, long_raw):
                    reader.reset()
                    ref = list(reader.decode([raw]))
                    delay = ref[0].delay_samples
                    length = sum(b.frames for b in ref if not b.filter_tail)
                    for channel, dst in enumerate(expected):
                        combined = array("f")
                        for b in ref:
                            combined.extend(b.planes[channel])
                        dst.extend(combined[delay:delay + length])
                self.assertEqual(planes, expected)


    def test_clone_suspended_raw_chunk(self):
        earbuds = library.capabilities()["truehd_binaural"]
        options = dict(presentation="fourth", layout="binaural" if earbuds else None, cloneable=earbuds)
        with library.truehd_reader(**options) as reader:
            it = reader.decode([self.raw])
            next(it)
            with reader.clone(22) as copy:
                tail = list(copy.decode([]))
            self.assertEqual([b.planes for b in tail], [b.planes for b in it])
            self.assertTrue(tail and all(b.epoch == 22 for b in tail))


    def test_exhaustion_and_replacement(self):
        with library.truehd_feed(self.init, max_attempts=2) as feed:
            feed.schedule(42)
            feed.finish()
            old = feed.next_request()
            feed.deliver(old.ticket, self.whole[:5], final=False)
            self.assertEqual(feed.fail(old.ticket), 1)
            retry = feed.next_request()
            self.assertEqual(retry.attempt, 2)
            self.assertEqual(feed.deliver(old.ticket, self.whole, final=True), "stale")
            with self.assertRaises(ooa.Error) as failed:
                feed.fail(retry.ticket)
            self.assertEqual(failed.exception.status_name, "io_error")
            with self.assertRaises(ooa.Error) as blocked:
                feed.next_unit()
            self.assertEqual(blocked.exception.diagnostic["segment"], 42)
            feed.drop_from(42)
            feed.schedule(42)
            feed.finish()
            feed.deliver(feed.next_request().ticket, self.whole)
            self.assertEqual(b"".join(u.data for u in iter(feed.next_unit, None)), self.raw)

    def test_truncated_prefix_and_reinit(self):
        with library.truehd_feed(self.init) as feed:
            feed.schedule(0)
            ticket = feed.next_request().ticket
            with self.assertRaises(ooa.Error):
                feed.initialize(b"bad")
            self.assertIsNone(feed.format)
            feed.initialize(self.init)
            feed.schedule(5)
            feed.finish()
            request = feed.next_request()
            self.assertEqual(feed.deliver(ticket, self.whole), "stale")
            feed.deliver(request.ticket, self.first)
            with self.assertRaises(ooa.Error) as truncated:
                feed.next_unit()
            self.assertEqual(truncated.exception.status_name, "corrupt")
            self.assertEqual(truncated.exception.diagnostic["byte"], len(self.first) - 1)
            feed.drop_from(5)
            feed.schedule(5)
            feed.schedule(6)
            feed.finish()
            for _ in range(2):
                feed.deliver(feed.next_request().ticket, self.whole)
            self.assertEqual(b"".join(u.data for u in iter(feed.next_unit, None)), self.raw)
            self.assertEqual(feed.duplicate_fragments, 1)


if __name__ == "__main__":
    host, dll, python_dir = sys.argv[1:4]
    preload_sanitizer(dll)
    del sys.argv[1:4]
    sys.path.insert(0, python_dir)
    import ooa
    library = ooa.Library(dll)
    unittest.main()
