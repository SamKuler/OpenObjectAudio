# SPDX-License-Identifier: Apache-2.0
"""TrueHD fourth-presentation signals rendered to time-aligned headphone PCM."""
import argparse
import array
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

from truehd_eight import pack
from truehd_fourth import THREE, evolution, fourth, minor, plain_block
from truehd_probe import DYNAMIC, unit
from truehd_render import LAYOUTS, RenderCase, dynamic_payload, points, timeline


FILTERS = ('oar-ambient', 'oar-direct', 'oar-reverberant')
EARS = struct.Struct('<2f')


def impulse(role, units=24):
    """A single sample on the first dynamic signal at frame 40."""
    silence = (0, 0, 0)
    data = fourth(THREE, 0, values=silence, steps=(14,) * 3,
                  extra=evolution(points(role, snap=True), 0))
    raw = ''.join(f'{x+128:08b}' for i in range(40) for x in (0, 96 if i == 0 else 0, 0))
    parts = [plain_block([0] * n) for n in (2, 6, 8)] + [pack('0' + raw + '1')]
    data += unit(b'', parts, input_timing=0)
    return data + b''.join(minor(i, silence) for i in range(2, units))


def speaker_sweep(*, rate=0, start=None):
    """One AU on each 7.1.4 role, then a simultaneous signed mix."""
    size = 40 << rate
    if start is None:
        start = 65520 if rate else 0
    names = LAYOUTS['7.1.4'].split()
    roles = ['LFE'] + [name for name in reversed(names) if name != 'LFE']
    payload = dynamic_payload(roles, has_lfe=True, snap=True)
    levels = {name: (-1)**i * (32 + 5*i) for i, name in enumerate(names)}
    rows = [{name: levels[name]} for name in names] + [levels] + [{}] * 8
    data = bytearray()
    for i, row in enumerate(rows):
        values = [row.get(role, 0) for role in roles]
        if i == 0:
            data += fourth(DYNAMIC, 0, values=values, steps=(14,) * len(roles), extra=evolution(payload, 0),
                           rate=rate, time=start)
        else:
            data += minor(start // size + i, values, size=size)
    # Book 0, quantization step 14 and signed 24-bit normalization.
    planes = tuple(array.array('f', (row.get(name, 0) / 512 for row in rows for _ in range(size)))
                   for name in names)
    return data, planes


class BinauralTests(RenderCase):
    library = None

    def test_native_rate_rejected_before_clock_selection(self):
        from truehd_native_rate import motion96
        # Default headphone mode checks the source rate before the OAMD clock.
        for offsets in ((0, 0), (7, 11)):
            with self.subTest(offsets=offsets):
                self.render(motion96(offsets), 'binaural', error='requires_48khz')

    def test_binaural_96k_alignment(self):
        from fixtures.mix_resample import resample
        from truehd_native_rate import speaker96, speaker96_rows

        if self.library is None:
            self.skipTest('scene API reference needs --library')
        # 177 source samples retain positions 0, 2, ... 176. Filter the
        # authored columns as a whole, including silence just past the end.
        rows = resample(speaker96_rows() + [(0.,) * 6], 96000, 48000)
        planes = tuple(array.array('f', plane) for plane in zip(*(row + (0.,) * 6 for row in rows)))
        with self.library.renderer('7.1.4', sample_rate=48000) as bed:
            speakers = bed.speakers
        for name in FILTERS:
            with self.subTest(filters=name):
                expected = self.scene_reference(speakers, planes, name)
                raw = self.render(speaker96(), 'binaural', '--binaural-96k', '--filters', name)
                self.compare(raw, expected, delta=1e-7)

    def test_binaural_96k_ranges_and_clocks(self):
        from truehd_native_rate import motion96

        options = ('binaural', '--binaural-96k')
        data = motion96((7, 11))
        self.render(data, *options, error='unsupported_oamd_clock')
        pcm = self.render(data, *options, '--evolution-clock', 'metadata-48k')
        self.assertEqual(len(pcm), 89 * EARS.size)
        self.assertEqual(pcm, self.render(motion96((14, 22)), *options, '--evolution-clock', 'pcm'))
        self.assertNotEqual(pcm, self.render(data, *options, '--evolution-clock', 'pcm'))
        cut = self.render(data, *options, '--evolution-clock', 'metadata-48k', '--start-sample', '39', '--frames', '50')
        self.assertEqual(cut, pcm[39 * EARS.size:])
        self.render(data, *options, '--evolution-clock', 'pcm', '--start-sample', '89', error='range_out_of_bounds')
        self.assertEqual(self.render(timeline(), *options), self.render(timeline(), 'binaural'))

    def test_sides_and_filter_length(self):
        for near, role in enumerate(('Ls', 'Rs')):
            data = impulse(role)
            for name in FILTERS:
                with self.subTest(role=role, filters=name):
                    raw = self.render(data, 'binaural', '--filters', name)
                    self.assertEqual(len(raw), 960 * EARS.size)
                    channels = list(zip(*EARS.iter_unpack(raw)))
                    # A 120-frame input ends before the first 256-sample
                    # processing block. Its entire output must come from drain.
                    short = self.render(impulse(role, 3), 'binaural', '--filters', name)
                    self.assertEqual(short, raw[:120 * EARS.size])
                    energy = [sum(x*x for x in plane) for plane in channels]
                    self.assertGreater(energy[near], 4 * energy[1 - near])
                    self.assertLess(max(abs(x) for plane in channels for x in plane[:40]), 1e-7)
                    self.assertGreater(max(abs(x) for x in channels[near][40:120]), 1e-4)
                    late = max(abs(x) for plane in channels for x in plane[40 + 256:])
                    if name == 'oar-direct':
                        self.assertLess(late, 1e-7)
                    else:
                        self.assertGreater(late, 1e-5)

    def test_filter_selection_errors(self):
        data = timeline()
        self.render(data, 'binaural', '--filters', 'unknown', error='unknown_binaural_filters')
        with tempfile.TemporaryDirectory() as tmp:
            source = Path(tmp) / 'input.thd'
            out = source.with_suffix('.f32le')
            source.write_bytes(data)
            result = subprocess.run([self.exe, '--target', '7.1.4', '--filters', 'oar-direct', source, out],
                                    capture_output=True, text=True)
            self.assertEqual(result.returncode, 2, result.stderr)
            self.assertFalse(out.exists())

    def test_timeline_and_cuts(self):
        # Clock wrap, interrupted ramp and a 33-frame final access unit.
        data = timeline()
        pcm = self.render(data, 'binaural')
        self.assertEqual(len(pcm), 353 * EARS.size)
        self.assertEqual(pcm, self.render(data, 'binaural', '--filters', 'oar-ambient'))
        for start, length in ((52, 25), (85, 177), (255, 1), (316, 37), (352, 1)):
            with self.subTest(start=start, length=length):
                cut = self.render(data, 'binaural', '--start-sample', str(start), '--frames', str(length))
                self.assertEqual(cut, pcm[start * EARS.size:(start + length) * EARS.size])
        self.render(data, 'binaural', '--start-sample', '320', '--frames', '34', error='range_out_of_bounds')
        invalid = timeline(last_extra=evolution(points('L'), 33))
        self.render(invalid, 'binaural', '--frames', '8', error='oamd_update_out_of_range')

    def scene_reference(self, speakers, planes, name):
        # Use the public scene API in a single call, independent of the
        # TrueHD adapter's 40-frame feeding, alignment and interleaving.
        ids = tuple(range(1, len(speakers) + 1))
        bed = ooa.scene.Element(1, 'direct_speakers', ids, speakers)
        count = len(planes[0])
        scene = ooa.scene.SceneFrame(0, 48000, 0, count, (None, None), ids, planes, (bed,))
        with self.library.renderer('binaural', sample_rate=48000, binaural_filters=name) as renderer:
            self.assertEqual(renderer.delay_samples, 255)
            block = renderer.process(scene)
            tail = renderer.drain()
            aligned = [(a + b)[255:255 + count] for a, b in zip(block.planes, tail.planes)]
            return list(zip(*aligned))

    def test_scene_reference(self):
        if self.library is None:
            self.skipTest('scene API reference needs --library')
        with self.library.renderer('7.1.4', sample_rate=48000) as bed:
            speakers = bed.speakers
        sweep, authored = speaker_sweep()
        data = timeline()
        rendered = struct.iter_unpack('<12f', self.render(data, '7.1.4'))
        timeline_planes = tuple(array.array('f', column) for column in zip(*rendered))
        for stream, planes in ((sweep, authored), (data, timeline_planes)):
            for name in FILTERS:
                with self.subTest(filters=name, frames=len(planes[0])):
                    expected = self.scene_reference(speakers, planes, name)
                    self.compare(self.render(stream, 'binaural', '--filters', name), expected, delta=0)


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('renderer')
    parser.add_argument('--library', type=Path)
    args, remaining = parser.parse_known_args()
    BinauralTests.exe = args.renderer
    if args.library:
        from python_wrapper_tests import preload_sanitizer
        preload_sanitizer(str(args.library))
        sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'python'))
        import ooa.scene
        BinauralTests.library = ooa.Library(args.library)
    unittest.main(argv=[sys.argv[0], *remaining])
