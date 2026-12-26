# SPDX-License-Identifier: Apache-2.0
"""Exercise HRA coverage with synthetic pulses and optional public-domain 7.1 signals."""
import argparse
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

from cli_tests import matroska_tracks, mkv_audio
from dts_corpus import ALIASES, WAV_ORDER, unpack
from dts_core_alignment import single
from dts_hd_mp4_cli import hd
from dts_xxch_reference_extensions import external_decode, pulse, unit
from fixtures.dts_embedded import alignment_parts, asset, multiplex, split
from fixtures.dts_hd_file import aupr, programmes
from streams_oracle import worker
from verify_audio_tests import verify_audio, write_wave


VERIFY = Path(__file__).resolve().parents[1] / 'tools' / 'verify_dts_hra.py'


class HraReference(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        root = Path(work.name)
        self.prefix = root / 'test'
        self.raw = root / 'test.dts'
        self.wrapped = root / 'test.dtshd'

    def mixed(self):
        packets = []
        # Same component mask throughout. The front XBR contribution is in
        # preroll or in an AU with SUMF clear. Only the surround pair qualifies.
        for i, channels in enumerate(((1,), (), (0,), (3,), (1, 3))):
            data = bytearray(unit(i, 7, 'xbr+x96', 48000, external=True, es=False, xbr_channels=channels))
            data[12] |= 0x30 if i < 4 else 0x10
            packets.append(data)
        stream = b''.join(packets)
        self.raw.write_bytes(stream)
        title = aupr(0, 5, 96000, 1024, 1024, 4096, groups=0x84b)
        self.wrapped.write_bytes(programmes(stream, [title])[0])
        self.references(stream, 1024)

    def references(self, stream, delay=0):
        # Local PCM is a control for the comparator only. The fixtures
        # supply independent expectations for the actual layer masks.
        decoded, meta = worker(STREAMS, 'dts-hra', stream, 'decode')
        pcm = verify_audio.floats(decoded)[delay*8:]
        self.planes = {role: pcm[i::8] for i, role in enumerate(meta['speakers'])}
        for role, samples in self.planes.items():
            write_wave(self.raw.parent / f'test_{ALIASES.get(role, role)}.wav', meta['sample_rate'], [samples])

    def run_check(self, path, required, *options):
        command = [sys.executable, '-B', VERIFY, 'check', STREAMS, path, self.prefix,
                   '--source', 'HRA verifier controls', '--reference-kind', 'self-test',
                   '--require', *required, '--min-snr-db', '80', *options]
        return subprocess.run(command, capture_output=True)

    def verify(self, path, required, *options):
        result = self.run_check(path, required, *options)
        self.assertTrue(result.stdout, result.stderr)
        report = json.loads(result.stdout)
        self.assertEqual(result.returncode, 0 if report['passed'] else 1)
        return report

    def test_layer_activity_on_the_flagged_pair(self):
        self.mixed()
        valid = self.verify(self.wrapped, ('xxch', 'x96', 'xbr', 'sums'))
        self.assertTrue(valid['passed'])
        self.assertEqual((valid['sample_rate'], valid['delay'], valid['samples']), (96000, 1024, 4096))
        self.assertEqual(valid['coverage']['matching_aus'], [3, 4])
        masks = valid['coverage']['activity_masks']
        self.assertEqual([row['xbr'] for row in masks], [2, 0, 1, 0x200, 0x202])
        self.assertTrue(all(row['x96'] == 0x787 and row['xxch'] == 0x180 for row in masks))
        missing = self.verify(self.wrapped, ('xxch', 'x96', 'xbr', 'sumf'))
        self.assertFalse(missing['passed'])
        self.assertEqual(missing['coverage']['matching_aus'], [])
        self.assertTrue(all(row['exact'] for row in missing['channels'].values()))

    def test_matching_aus_have_their_own_snr(self):
        # The centre is silent in both measured AUs, then active in the last one.
        def late_centre(ch, group, band):
            return (0,) * 8 if ch == 0 and group < 10 else pulse(ch, group, band)

        packets = []
        with patch('dts_xxch_reference_extensions.pulse', late_centre):
            for i in range(6):
                data = bytearray(unit(i, 7, 'xbr', 48000, external=True, es=False, xbr_channels=(1,)))
                if i in (0, 2, 4):
                    data[12] |= 0x20
                packets.append(data)
        delay = 41  # AU 0 is only partly present in the reference.
        stream = b''.join(packets)
        self.raw.write_bytes(stream)
        self.references(stream, delay)
        options = (self.raw, ('xxch', 'xbr', 'sumf'), '--delay', str(delay))
        self.assertTrue(self.verify(*options)['passed'])

        # A gain error on just the two disjoint SUMF windows gives 78 dB
        # there but over 80 dB once the rest of the track is included.
        left = [v * 1.000125 if (i + delay) // 512 in (2, 4) else v
                for i, v in enumerate(self.planes['FL'])]
        write_wave(self.prefix.with_name('test_L.wav'), 48000, [left])
        report = self.verify(*options)
        self.assertEqual(report['coverage']['matching_aus'], [2, 4])
        self.assertTrue(all(row['passed'] for row in report['channels'].values()))
        self.assertFalse(report['passed'])
        focused = report['matching_channels']
        self.assertEqual([role for role, row in focused.items() if not row['passed']], ['FL'])
        self.assertAlmostEqual(focused['FL']['snr_db'], 78.06, places=2)
        self.assertTrue(focused['FC']['exact'] and focused['FC']['reference_silent'])

        # Silent reference samples cannot excuse a nonzero decoded output.
        wrong = [0 if (i + delay) // 512 in (2, 4) else v for i, v in enumerate(self.planes['FL'])]
        write_wave(self.prefix.with_name('test_L.wav'), 48000, [wrong])
        mismatch = self.verify(*options)['matching_channels']['FL']
        self.assertTrue(mismatch['reference_silent'])
        self.assertFalse(mismatch['passed'])

    def test_public_reference_crop(self):
        if not args.corpus:
            self.skipTest('requires dcadec-samples and FFmpeg')
        for layer, rate in (('xbr', 48), ('x96', 96)):
            with self.subTest(layer=layer):
                title = unpack(args.corpus / f'{layer}_xxch_71_24_{rate}_3840.dtshd')
                self.raw.write_bytes(title.stream)
                frames = title.units * title.block
                ref = external_decode(args.ffmpeg, title.stream, WAV_ORDER[8], title.rate, frames)
                # Use unmodified HRA. At both ends leave one sample of the adjacent
                # AU outside the reference so only AU 3 qualifies for coverage.
                start, stop = title.delay + 1, title.delay + 3 * title.block - 1
                for role, samples in ref.items():
                    plane = [v / 2**23 for v in samples[start:stop]]
                    write_wave(self.prefix.with_name(f'test_{role}.wav'), title.rate, [plane])
                options = (self.raw, ('xxch', layer), '--delay', str(start))
                clean = self.verify(*options)
                self.assertTrue(clean['passed'])
                self.assertTrue(all(row['exact'] for row in clean['channels'].values()))
                self.assertEqual(clean['coverage']['flag_counts'], {})
                self.assertEqual(clean['coverage']['matching_aus'], [3])
                self.assertEqual(clean['coverage']['matching_ranges'], [[title.block - 1, 2 * title.block - 1]])

                # Change the reference level of that AU only, keeping every coded bit.
                left = [v * (1.000125 if i // title.block == 3 else 1) / 2**23
                        for i, v in enumerate(ref['L'][start:stop], start)]
                write_wave(self.prefix.with_name('test_L.wav'), title.rate, [left])
                wrong = self.verify(*options)
                self.assertTrue(wrong['channels']['FL']['passed'])
                self.assertFalse(wrong['matching_channels']['FL']['passed'])
                self.assertFalse(wrong['passed'])

    def test_filter_tail_does_not_activate_a_pair(self):
        def silent_front(ch, group, band):
            return (0,) * 8 if ch in (1, 2) else pulse(ch, group, band)

        first = unit(0, 7, 'none', 48000, external=True, es=False)
        with patch('dts_xxch_reference_extensions.pulse', silent_front):
            second = bytearray(unit(1, 7, 'none', 48000, external=True, es=False))
        second[12] |= 0x20
        self.raw.write_bytes(first + second)
        self.references(first + second, 512)
        for role in ('FL', 'FR'):
            self.assertTrue(any(self.planes[role]))
        result = self.verify(self.raw, ('xxch', 'sumf'), '--delay', '512')
        self.assertTrue(all(ch['exact'] for ch in result['channels'].values()))
        self.assertEqual(result['coverage']['matching_aus'], [])
        self.assertFalse(result['passed'])

    def test_joint_numbering(self):
        root = self.raw.parent
        subprocess.run([FIXTURE, root], check=True)
        self.raw.write_bytes((root / 'xxch-join.dts').read_bytes())
        for coding, name in [('local', 'lsr'), ('dca', 'rss')]:
            self.references((root / f'xxch-{name}.dts').read_bytes())
            result = self.verify(self.raw, ('xxch', 'x96'), '--delay', '0', '--joint-coding', coding)
            self.assertTrue(result['passed'])
            self.assertEqual(result['joint_coding'], coding)
            self.assertTrue(all(ch['exact'] for ch in result['channels'].values()))
        wrong = self.verify(self.raw, ('xxch', 'x96'), '--delay', '0', '--joint-coding', 'local')
        self.assertFalse(wrong['passed'])
        self.assertEqual([k for k, v in wrong['channels'].items() if not v['passed']], ['Rsr'])
        self.assertEqual(self.run_check(self.raw, ('xxch', 'x96'), '--delay', '0').returncode, 1)

    def test_fragmented_core(self):
        root = self.raw.parent
        subprocess.run([FIXTURE, root], check=True)
        frames = [bytearray(v) for v in hd(root / 'xxch-5.dts', repeat=2).samples[:4]]
        for i, data in enumerate(frames):
            data[12] |= 0x20 if i < 2 else 0x10
        self.references(b''.join(frames))
        # Each first packet carries only the Core sync, each following
        # packet finishes its header and audio. XXCH remains one per AU.
        parts = alignment_parts(frames, 2, kind=20, channels=8)
        self.raw.write_bytes(b''.join(single(parts)))
        for flag, positions in [('sumf', [0, 1]), ('sums', [2, 3])]:
            result = self.verify(self.raw, ('xxch', flag), '--delay', '0')
            self.assertTrue(result['passed'])
            self.assertEqual(result['coverage']['matching_aus'], positions)
            self.assertTrue(all(ch['exact'] for ch in result['channels'].values()))

    def test_selected_core_and_presentation_clock(self):
        root = self.raw.parent
        subprocess.run([FIXTURE, root], check=True)
        companion = hd(root / 'ma-192000.dts').samples
        packets, selected = [], []
        # The outer Core belongs to asset 0. Presentation 0 selects a
        # different, embedded Core. Rotate the HRA and MA descriptors.
        for i, (other, ma) in enumerate(zip(hd(root / 'xxch-5.dts').samples, companion)):
            outer, xxch = split(unit(i, 7, 'none', 48000, external=True, es=False))
            outer = outer[:12] + bytes([outer[12] | 0x20]) + outer[13:]
            data = bytearray(other)
            if i:
                data[12] |= 0x10
            selected.append(data)
            embedded, rear = split(data)
            base, xll = split(ma)
            parts = (asset(outer, kind=5, channels=8, extra=xxch),
                     asset(base, kind=21, rate=192000, extra=xll),
                     asset(embedded, kind=20, channels=8, extra=rear))
            order = (i, (i + 1) % 3, (i + 2) % 3)
            packets.append(outer + multiplex(parts, order=order, masks=(4, 1, 2), links=(2, 0, 1)))

        headers = [aupr(2, 3, 192000, 2048, 0, 6144), aupr(1, 3, 48000, 512, 0, 1536, groups=0x84b),
                   aupr(0, 3, 48000, 512, 512, 1024, groups=0x84b)]
        self.wrapped.write_bytes(programmes(b''.join(packets), headers, before=1)[0])
        self.references(b''.join(selected), 512)
        source = root / 'two.mkv'
        track = mkv_audio(b'A_DTS', channels=8)
        source.write_bytes(matroska_tracks([track, track], [(1, 0, tuple(selected), 0, 'ebml', 32),
                                                           (2, 0, tuple(packets), 0, 'ebml', 32)]))
        for path, options in [(self.wrapped, []), (source, ['--coded-stream', '1', '--delay', '512'])]:
            with self.subTest(path=path):
                result = self.verify(path, ('xxch', 'sums'), '--presentation', '0', *options)
                self.assertTrue(result['passed'])
                self.assertEqual((result['presentation'], result['asset_index'], result['delay']), (0, 2, 512))
                self.assertTrue(all(ch['exact'] for ch in result['channels'].values()))
                self.assertEqual(result['coverage']['matching_aus'], [1, 2])
                self.assertEqual(result['coverage']['flag_counts'], {'sums': 2})
                self.assertEqual(result['coverage']['declared'], {'xxch': 3})

    def test_reference_layout_and_clock(self):
        self.mixed()
        # A matched subset of the expected speakers must not pass by itself.
        extra = self.prefix.with_name('test_Cs.wav')
        write_wave(extra, 96000, [self.planes['FC']])
        self.assertEqual(self.run_check(self.wrapped, ('xxch',)).returncode, 1)
        extra.unlink()
        write_wave(self.prefix.with_name('test_C.wav'), 48000, [self.planes['FC']])
        self.assertEqual(self.run_check(self.wrapped, ('xxch',)).returncode, 1)

    def test_raw_delay_and_channel_identity(self):
        self.mixed()
        self.assertTrue(self.verify(self.raw, ('xxch',), '--delay', '1024')['passed'])
        self.assertFalse(self.verify(self.raw, ('xxch',), '--delay', '1023')['passed'])
        write_wave(self.prefix.with_name('test_Lss.wav'), 96000, [self.planes['Lsr']])
        report = self.verify(self.wrapped, ('xxch', 'x96', 'xbr', 'sums'))
        self.assertFalse(report['passed'])
        self.assertEqual([k for k, v in report['channels'].items() if not v['passed']], ['Lss'])


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('streams', type=Path)
    parser.add_argument('fixture', type=Path)
    parser.add_argument('--corpus', type=Path, help='also check the public dcadec-samples 7.1 HRA files')
    parser.add_argument('--ffmpeg', default='ffmpeg')
    args, tests = parser.parse_known_args()
    STREAMS, FIXTURE = args.streams, args.fixture
    unittest.main(argv=[__file__, *tests])
