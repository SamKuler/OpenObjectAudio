# SPDX-License-Identifier: Apache-2.0
"""Seek a mixed-rate ExSS programme on its original output clock."""
import json
from pathlib import Path
import re
from struct import pack, unpack_from
import subprocess
import sys
import tempfile
import unittest

from cli_tests import matroska_tracks, wav_payload
from dts_express_container import mkv_entry, movie
from dts_hd_mp4_cli import hd
from dts_mix_host_cli import THREE_CLOCK_ORDERS, mix_timing, quarter_rate_mix, three_clock_mix
from dts_mp4_cli import clip, rows
from dts_mp4_fixture import Track, pcm_track
from fixtures.dts_embedded import CLOCKS, alignment_parts, core_parts, joined_core, low_rate_core, split
from fixtures.dts_mix import Direct, matrix_programme, mix_au, xll_parts


# The first physical asset is a stereo Core in ExSS (construction 19).
DDTS = pack('>IIIBIHB', 48000, 0, 0, 24, 19 << 25 | 31 << 18, 2, 0x80)


class MixSeek(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.root = Path(tmp.name)
        subprocess.run([fixture, cls.root], check=True)
        cls.low = hd(cls.root / 'core-varying.dts', repeat=8).samples
        cls.high = hd(cls.root / 'ma-96000.dts', repeat=8).samples
        cls.raw = cls.root / 'mix.dts'
        cls.wave = cls.root / 'mix.wav'
        cls.schedule = cls.root / 'ranges.txt'

    def units(self, rate, count, period=1, preroll=False):
        low = alignment_parts(self.low[:count], period, kind=19, mix=True)
        high = alignment_parts(self.high[:count], period, rate=96000, buffered=preroll, mix=True)
        # Asset ID 0 sets the output rate. Keep the first physical
        # descriptor at 48 kHz for ddts, then alternate the wire order.
        voices, rates = ((low, high), (48000, 96000)) if rate == 48000 else ((high, low), (96000, 48000))
        return tuple(mix_au(pair, (None, Direct((61, 49, 55, 0)[i % 4])), rates=rates,
                            order=(0, 1) if rates[i % 2] == 48000 else (1, 0))
                     for i, pair in enumerate(zip(*voices)))

    def render(self, source, rate, target, options):
        cmd = [cli, 'render', source, '--dts-native-mix', '--presentation', '0', '--target', target,
               '--overwrite', '-o', self.wave, *options]
        proc = subprocess.run(cmd, capture_output=True, text=True)
        self.assertEqual(proc.returncode, 0, (cmd, proc.stderr))
        wave = self.wave.read_bytes()
        self.assertEqual(unpack_from('<HI', wave, wave.index(b'fmt ') + 10), (2, rate))
        report = rows(self.wave.with_suffix('.wav.jsonl').read_text(encoding='utf-8'))
        pcm = wav_payload(self.wave)
        self.assertEqual(len(pcm), report[-1]['exported_samples'] * 8)
        return pcm, report

    def compare(self, source, rate, decoded, boundary, *, options=(), target='2.0', expected=None, budget=32,
                lowest=None):
        pcm, sequential = self.render(source, rate, target, options)
        length = len(pcm) // 8
        if expected is None:
            self.assertEqual(length, decoded)
            self.assertTrue(any(pcm))
        else:
            self.assertTrue(pcm == expected, 'container edits differ from the raw programme')
        # Read the last sample, jump across a group or edit, force a full
        # replay, and return to the final filter history a second time.
        cuts = [(length - 1, 1), (boundary - 9, 35), (0, length), (length - 257, 257), (length - 1, 1)]
        self.schedule.write_text(''.join(f'{a} {n}\n' for a, n in cuts), encoding='ascii')
        actual, report = self.render(source, rate, target, (*options, '--ranges', self.schedule,
                                                           '--interval', '256', '--max-checkpoints', str(budget)))
        self.assertEqual((report[0]['decoded_samples'], report[0]['edited_samples']), (decoded, length))
        self.assertEqual(report[0]['exss_mix_lookahead_samples'], mix_timing(rate, lowest=lowest)[1])
        self.assertLessEqual(report[-1]['checkpoints'], budget)
        for output in (sequential, report):
            segment, = (row for row in output if row['type'] == 'segment')
            self.assertEqual(segment.get('delay_samples', 0), 255 if target == 'binaural' else 0)
        requests = [row for row in report if row['type'] == 'range']
        self.assertEqual([(r['start'], r['count']) for r in requests], cuts)
        self.assertTrue(all(r['decoder_preroll_frames'] == 0 for r in requests))
        self.assertTrue(actual == b''.join(clip(pcm, a, a + n, 2) for a, n in cuts),
                        'range PCM differs from sequential rendering')
        return pcm, requests[0]

    def test_single_au_and_checkpoints(self):
        for rate in (48000, 96000):
            ticks = 512 * rate // 48000
            for count, budget in ((1, 1), (12, 3), (12, 32)):
                with self.subTest(rate=rate, count=count, budget=budget):
                    self.raw.write_bytes(b''.join(self.units(rate, count)))
                    _, last = self.compare(self.raw, rate, count * ticks, count * ticks // 2, budget=budget)
                    if count > 1:
                        self.assertGreater(last['checkpoint_frame'], 0)
                        self.assertLess(last['bytes_read'], self.raw.stat().st_size)

    def test_44100_group_boundaries(self):
        ma = hd(self.root / 'ma-88200.dts', repeat=4).samples
        low = alignment_parts(tuple(split(au)[0] for au in ma), 4, kind=19, rate=44100, mix=True)
        high = alignment_parts(ma, 2, rate=88200, mix=True)
        for voices, rates, ticks in (((low, high), (44100, 88200), 512), ((high, low), (88200, 44100), 1024)):
            units = tuple(mix_au(pair, (None, Direct(61)), clock=44100, rates=rates) for pair in zip(*voices))
            self.raw.write_bytes(b''.join(units))
            rate = rates[0]
            count = ticks * len(units)
            with self.subTest(rate=rate):
                full, _ = self.compare(self.raw, rate, count, ticks * 4)
                # The 44.1 kHz track delay rounds to one sample on the
                # 88.2 kHz output and zero on the 44.1 kHz output.
                mkv = self.root / 'clock.mkv'
                entry = mkv_entry(2, 44100, codec_delay_ns=8000)
                mkv.write_bytes(matroska_tracks([entry], [(1, 0, units, 0, 'ebml', None)]))
                first = 1 if rate == 88200 else 0
                self.compare(mkv, rate, count, ticks * 4 - first, expected=clip(full, first, count, 2))

    def test_matrix_input_recovery(self):
        ma = hd(self.root / 'ma-stereo.dts').samples
        units = matrix_programme(ma, (self.root / 'matrix-12000.xll').read_bytes(), 12000)
        self.raw.write_bytes(b''.join(units))
        full, _ = self.compare(self.raw, 48000, 4096, 3072, lowest=12000)
        # Both XLL assets are ready at AU 2. The second stream change
        # and its fade remain audible inside this laced Block.
        mkv = self.root / 'matrix.mkv'
        mkv.write_bytes(matroska_tracks([mkv_entry(2)], [(1, 0, units, 1_000_000, 'ebml', None)]))
        row, = rows(subprocess.check_output([cli, 'tracks', mkv], text=True))
        self.assertEqual([p['codec_supported'] for p in row['dts_presentations']], [True, True, False])
        self.compare(mkv, 48000, 3072, 2048, lowest=12000, options=('--dts-start-at-xll',),
                     expected=clip(full, 1024, 4096 - 48, 2))

    def test_three_clock_checkpoints(self):
        # The 4x XLL voice primes for one AU within a four-AU Core group.
        # Replay crosses the resulting three-AU boundary. The Matroska
        # Block cuts 10 ms from the group released by finish().
        options = ('--dts-start-at-xll',)
        mkv = self.root / 'three.mkv'
        for clock in CLOCKS:
            for factors in THREE_CLOCK_ORDERS:
                rate = clock * factors[0]
                ticks = 512 * factors[0]
                with self.subTest(rate=rate):
                    units = three_clock_mix(self.root, clock, factors, repeat=4, period=4, buffered=True)
                    decoded = (len(units) - 1) * ticks
                    self.raw.write_bytes(b''.join(units))
                    full, last = self.compare(self.raw, rate, decoded, 3 * ticks, options=options)
                    self.assertGreaterEqual(last['checkpoint_frame'], 3 * ticks)
                    self.assertLess(last['bytes_read'], sum(map(len, units[1:])))
                    lace = (units[0] + units[1], *units[2:])
                    mkv.write_bytes(matroska_tracks([mkv_entry(2, clock)], [(1, 0, lace, 10_000_000, 'ebml', None)]))
                    self.compare(mkv, rate, decoded, 3 * ticks, options=options,
                                 expected=clip(full, 0, decoded - rate // 100, 2))

    def test_quarter_rate_lace(self):
        mkv = self.root / 'quarter.mkv'
        # Declare the other asset's rate. CodecDelay removes one 8 kHz
        # sample or sixteen 128 kHz samples. The last lace loses 3 ms.
        for rate, track, ticks, first in ((8000, 128000, 256, 1), (128000, 8000, 4096, 16)):
            with self.subTest(rate=rate):
                units = quarter_rate_mix(self.root, (rate, track))
                decoded = ticks * len(units)
                self.raw.write_bytes(b''.join(units))
                full, last = self.compare(self.raw, rate, decoded, ticks, lowest=8000)
                self.assertGreaterEqual(last['checkpoint_frame'], ticks)
                entry = mkv_entry(2, track, codec_delay_ns=125000)
                mkv.write_bytes(matroska_tracks([entry], [(1, 0, units, 3_000_000, 'ebml', 96)]))
                self.compare(mkv, rate, decoded, ticks - first, lowest=8000,
                             expected=clip(full, first, decoded - 3 * rate // 1000, 2))

    def test_half_group_preroll(self):
        # The MA sync consumes one 512-tick AU. The first audible low
        # sample belongs to the second half of the first Core group.
        cores = tuple(low_rate_core(c, 12000) for c in self.low[:8])
        slow = tuple(part for i in range(0, len(cores), 2)
                     for part in core_parts(joined_core(cores[i:i + 2]), 4, mix=True))
        ma = hd(self.root / 'ma-192000.dts', repeat=6).samples[:len(slow)]
        fast = alignment_parts(ma, 2, rate=192000, buffered=True, mix=True)
        for rates, voices, ticks in (((12000, 192000), (slow, fast), 128),
                                     ((192000, 12000), (fast, slow), 2048)):
            with self.subTest(primary=rates[0]):
                units = tuple(mix_au(pair, (None, Direct(61)), rates=rates, order=(i % 2, 1 - i % 2))
                              for i, pair in enumerate(zip(*voices)))
                self.raw.write_bytes(b''.join(units))
                _, last = self.compare(self.raw, rates[0], (len(slow) - 1) * ticks, 3 * ticks,
                                       options=('--dts-start-at-xll',), lowest=12000)
                self.assertGreaterEqual(last['checkpoint_frame'], 3 * ticks)
                self.assertLess(last['bytes_read'], self.raw.stat().st_size)

    def test_external_quarter_rate_core(self):
        # Only asset 1 has an ExSS descriptor. The separate Core supplies
        # the 11.025 kHz output clock and spans 1024 ticks at 44.1 kHz.
        # Each MA adds 4096 samples. Restore a checkpoint after the
        # 16:1 filter has discarded its first block of input history.
        extra = hd(self.root / 'ma-176400-ticks-1024.dts', repeat=2).samples
        cores = (low_rate_core(c, 11025) for c in self.low)
        units = tuple(core + mix_au((core, aux), (None, Direct(55 if i % 2 else 61)),
                                    order=(1,), masks=(3,), rates=(11025, 176400), clock=44100, ticks=1024)
                      for i, (core, aux) in enumerate(zip(cores, xll_parts(extra, buffered=False))))
        self.raw.write_bytes(b''.join(units))
        _, last = self.compare(self.raw, 11025, 256 * len(units), 768, lowest=11025)
        self.assertGreaterEqual(last['checkpoint_frame'], 512)
        self.assertLess(last['bytes_read'], self.raw.stat().st_size)

    def test_split_core_and_preroll(self):
        # The first physical AU primes XLL inside a split Core. The
        # remaining intervals must retain their original group boundary.
        for rate, period in ((48000, 2), (96000, 4), (48000, 8)):
            with self.subTest(rate=rate, period=period):
                count = period * 3
                ticks = 512 * rate // 48000
                options = ('--dts-start-at-xll',)
                self.raw.write_bytes(b''.join(self.units(rate, count, period, preroll=True)))
                pcm, last = self.compare(self.raw, rate, (count - 1) * ticks, (period - 1) * ticks, options=options)
                self.assertGreaterEqual(last['checkpoint_frame'], (period - 1) * ticks)
                self.raw.write_bytes(b''.join(self.units(rate, count, preroll=True)))
                flat, _ = self.render(self.raw, rate, '2.0', options)
                self.assertTrue(pcm == flat, 'grouping changed the primed mix')

    def test_handoff_during_xll_preroll(self):
        # The first primary leaves before the first audible AU. The
        # prefetched replacement, edits and checkpoints all keep its clock.
        data = (self.root / 'xll-96.dts').read_bytes()
        size = len(data) // 3
        high = tuple(data[i:i + size] for i in range(0, len(data), size)) * 4
        low = ((self.root / 'xll-stereo.dts').read_bytes(),) * len(high)
        masks = (7, 6, 6, 7, 6, 7, 7, 6, 7, 7, 6, 6)
        for rate, bed, promoted in ((48000, low, high), (96000, high, low)):
            with self.subTest(rate=rate):
                first = xll_parts(bed, kind=17, buffered=False)
                second = xll_parts(promoted, kind=17)
                units = tuple(mix_au(parts, (None, Direct(61, secondary=False), Direct(61)), masks=(mask,),
                                     rates=(rate, 144000 - rate, 48000), order=(2, 0, 1))
                              for parts, mask in zip(zip(first, second, self.low), masks))
                self.raw.write_bytes(b''.join(units))
                full, _ = self.render(self.raw, rate, '2.0', ())
                ticks = 512 * rate // 48000
                count = (len(units) - 1) * ticks
                opts = ('--dts-start-at-xll',)
                _, last = self.compare(self.raw, rate, count, 2 * ticks, options=opts, expected=full[ticks * 8:])
                self.assertGreater(last['checkpoint_frame'], 0)
                # The movie starts inside the second active set and replays
                # the same cut after a jump forward to the new primary.
                edits = ((777, 1123), (5160, 700), (777, 1123))
                track = Track(units, 512, 48000, DDTS, 48000, edits, fourcc=b'dtsh')
                path = self.root / 'handoff.mp4'
                path.write_bytes(movie(track, movie_clock=48000, fragmented=True, fragment_size=2)[0])
                factor = rate // 48000
                expected = b''.join(clip(full, a * factor, (a + n) * factor, 2) for a, n in edits)
                self.compare(path, rate, count, edits[0][1] * factor, expected=expected, options=opts)

    def test_container_edits(self):
        count = 12
        tail = (count * 512 - 1712, 1712)
        early = (35, 660)
        forward = (early, (982, 534), tail)
        replay = (tail, early, (613, 1781), (187, 205), early, tail)
        for rate in (48000, 96000):
            scale = rate // 48000
            decoded = (count - 1) * 512 * scale
            units = self.units(rate, count, period=4, preroll=True)
            self.raw.write_bytes(b''.join(units))
            options = ('--dts-start-at-xll',)
            full, _ = self.render(self.raw, rate, '2.0', options)
            self.assertEqual(len(full), decoded * 8)
            # The first packet straddles the preroll boundary. A trailing
            # 5 ms trim belongs to the group delivered by dts_finish.
            lace = (units[0] + units[1], *units[2:])
            mkv = self.root / 'mix.mkv'
            mkv.write_bytes(matroska_tracks([mkv_entry(2)], [(1, 0, lace, 5_000_000, 'ebml', 128)]))
            with self.subTest(rate=rate, kind='mkv'):
                self.compare(mkv, rate, decoded, 1536 * scale, options=options,
                             expected=clip(full, 0, decoded - 240 * scale, 2))
            # MP4 media and movie clocks are 48 kHz for both programmes.
            # On replay, preroll clips both visits to the early interval and removes
            # [187, 392) entirely. Edits 2 and 3 both play [613, 695).
            for edits in (forward, replay):
                track = Track(units, 512, 48000, DDTS, 48000, edits, fourcc=b'dtsh')
                spans = [clip(full, max(0, start - 512) * scale, (start + n - 512) * scale, 2)
                         for start, n in edits if start + n > 512]
                for fragmented in (False, True):
                    with self.subTest(rate=rate, fragmented=fragmented, edits=edits):
                        path = self.root / 'mix.mp4'
                        path.write_bytes(movie(pcm_track(), track, movie_clock=48000, fragmented=fragmented,
                                               fragment_size=3)[0])
                        _, last = self.compare(path, rate, decoded, len(spans[0]) // 8,
                                               options=(*options, '--stream', '1'), expected=b''.join(spans))
                        self.assertGreater(last['checkpoint_frame'], 0)

    def test_binaural_tail(self):
        if not json.loads(subprocess.check_output([cli, 'capabilities']))['features']['scene_binaural']:
            self.skipTest('requires scene binaural rendering')
        self.raw.write_bytes(self.units(48000, 1)[0])
        self.compare(self.raw, 48000, 512, 256, target='binaural')
        # Centre the render clock between two converted voices. FIR support
        # is compensated in the mixer, independently of the renderer tail.
        high = hd(self.root / 'ma-192000-ticks-1024.dts', repeat=2).samples
        main = (split(au)[0] for au in high)
        low = (low_rate_core(c, 12000) for c in self.low)
        triple = tuple(mix_au(voices, (None, Direct(61, secondary=False), Direct(55)),
                              masks=(7,), rates=(48000, 12000, 192000), ticks=1024)
                       for voices in zip(main, low, xll_parts(high, buffered=False)))
        self.raw.write_bytes(b''.join(triple))
        self.compare(self.raw, 48000, len(triple) * 1024, 1024, target='binaural', lowest=12000)
        # The final one-AU group releases an eight-AU frame. The last
        # 159 audible frames come from the renderer drain after the trim.
        units = tuple(au for period in (2, 4, 8, 1) for au in self.units(48000, period, period))
        self.raw.write_bytes(b''.join(units))
        full, _ = self.render(self.raw, 48000, 'binaural', ())
        path = self.root / 'ears.mkv'
        path.write_bytes(matroska_tracks([mkv_entry(2)], [(1, 0, units, 2_000_000, 'ebml', 160)]))
        self.compare(path, 48000, 15 * 512, 14 * 512, target='binaural',
                     expected=clip(full, 0, 15 * 512 - 96, 2))
        # After a one-AU XLL preroll the renderer starts at sample 512.
        # Repeat part of its drain around the very first audible sample.
        units = self.units(48000, 12, period=4, preroll=True)
        self.raw.write_bytes(b''.join(units))
        options = ('--dts-start-at-xll',)
        full, _ = self.render(self.raw, 48000, 'binaural', options)
        tail = (12 * 512 - 159, 159)
        edits = (tail, (512, 1560), tail)
        track = Track(units, 512, 48000, DDTS, edits=edits, fourcc=b'dtsh')
        path = self.root / 'ears.mp4'
        path.write_bytes(movie(track, movie_clock=48000)[0])
        self.compare(path, 48000, 11 * 512, 159, target='binaural', options=options,
                     expected=full[-159 * 8:] + full[:1560 * 8] + full[-159 * 8:])

    def test_failed_group_origin(self):
        # Scale 62 in the first fragment fails when the group closes.
        # The preceding complete group is still waiting for lookahead.
        low = alignment_parts(self.low[:2], 2, kind=19, mix=True)
        high = alignment_parts(self.high[:2], 2, rate=96000, mix=True)
        broken = tuple(mix_au(pair, (None, Direct(61 if i else 62)), rates=(48000, 96000))
                       for i, pair in enumerate(zip(low, high)))
        self.schedule.write_text('0 1\n', encoding='ascii')
        path = self.root / 'broken.mp4'
        out = self.root / 'broken.wav'
        for preroll in (False, True):
            with self.subTest(preroll=preroll):
                prefix = self.units(48000, 1 + preroll, preroll=preroll)
                track = Track(prefix + broken, 512, 48000, DDTS, fourcc=b'dtsh')
                data, offsets = movie(pcm_track(), track, movie_clock=48000, fragmented=True, fragment_size=1)
                path.write_bytes(data)
                cmd = [cli, 'render', path, '--dts-native-mix', '--stream', '1', '--presentation', '0',
                       '--target', '2.0', '--ranges', self.schedule, '-o', out]
                if preroll:
                    cmd.append('--dts-start-at-xll')
                proc = subprocess.run(cmd, capture_output=True, text=True)
                self.assertEqual(proc.returncode, 1, proc.stderr)
                location = re.search(r'AU at byte (\d+)', proc.stderr)
                self.assertIsNotNone(location, proc.stderr)
                self.assertEqual(int(location[1]), offsets[1][len(prefix)], proc.stderr)
                self.assertFalse(out.exists())


if __name__ == '__main__':
    cli, fixture = sys.argv[1:3]
    unittest.main(argv=[sys.argv[0], *sys.argv[3:]])
