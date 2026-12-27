# SPDX-License-Identifier: Apache-2.0
"""DTS-HD mix delivery on raw, laced and edited timelines."""
import argparse
from pathlib import Path
from struct import iter_unpack, pack
import subprocess
import sys
import tempfile
import unittest

from cli_tests import matroska_tracks, wav_payload
from dts_express_container import mkv_entry, movie
from dts_exss_chain import substream
from dts_hd_mp4_cli import hd
from dts_mp4_cli import clip, rows
from dts_mp4_fixture import Track, pcm_track
from fixtures.dts_embedded import CLOCKS, alignment_parts, low_rate_core, omit_static, reference_clock, split
from fixtures.dts_mix import Direct, matrix_programme, mix_au, stereo_mix, xll_parts
from fixtures.mix_resample import resample


MIX = ('--dts-native-mix', '--presentation', '0')
START = '--dts-start-at-xll'
THREE_CLOCK_ORDERS = ((1, 4, 2), (2, 1, 4), (4, 1, 2))


def mix_timing(rate, *, ticks=512, lowest=None):
    """Express the AU duration and the slowest voice's FIR support in output samples."""
    clock = reference_clock(rate)
    factor = rate // (lowest or clock)
    return ticks * rate // clock, (72 if clock == 44100 else 40) * factor


def quarter_rate_mix(root, rates):
    """Quarter-rate Core and 4x MA over the same 1024 reference ticks."""
    low, high = sorted(rates)
    cores = tuple(low_rate_core(c, low) for c in hd(root / 'core-varying.dts').samples)
    ma = xll_parts(hd(root / f'ma-{high}-ticks-1024.dts').samples, buffered=False)
    voices = {low: cores, high: ma}
    # ddts can describe the 4096-sample MA as its first physical asset.
    order = (rates.index(high), rates.index(low))
    return tuple(mix_au(pair, (None, Direct(61 if i == 0 else 49)), masks=(3,), rates=rates,
                        clock=reference_clock(low), ticks=1024, order=order)
                 for i, pair in enumerate(zip(*(voices[rate] for rate in rates))))


def three_clock_mix(root, clock, factors, *, repeat=1, period=1, buffered=False):
    """Core, 2x MA and 4x MA. The 4x voice can span multiple AUs or arrive early."""
    mid, high = (hd(root / f'ma-{clock * n}.dts', repeat=repeat).samples for n in (2, 4))
    voices = {1: tuple(split(au)[0] for au in mid), 2: xll_parts(mid, buffered=False),
              4: alignment_parts(high, period, rate=4 * clock, buffered=buffered, mix=True)}
    rates = tuple(clock * n for n in factors)
    units = []
    for i, parts in enumerate(zip(*(voices[n] for n in factors))):
        # The first physical descriptor in AU 0 is the Core for ddts.
        # Rotate every AU while logical ID 0 keeps the output clock.
        order = tuple((factors.index(1) + i + j) % 3 for j in range(3))
        controls = (None, Direct((61, 49, 55)[i % 3], secondary=False), Direct(55 if i % 2 else 61))
        units.append(mix_au(parts, controls, clock=clock, rates=rates, order=order, masks=(7,)))
    return tuple(units)


def mp4(units, edits, *, first_rate=48000, fragmented=False):
    # The first physical asset is either the Core or the standalone XLL.
    clock = reference_clock(first_rate)
    flags = (19 << 25 if first_rate == clock else 1 << 30 | 17 << 25) | 31 << 18
    ddts = pack('>IIIBIHB', first_rate, 0, 0, 24, flags, 2, 0x80)
    track = Track(units, 512, first_rate, ddts, clock, edits, fourcc=b'dtsh')
    data, offsets = movie(pcm_track(), track, movie_clock=clock, fragmented=fragmented, fragment_size=1)
    return data, offsets[1]


class HostMix(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.root = Path(tmp.name)
        subprocess.run([args.fixture, cls.root], check=True)
        cls.low = hd(cls.root / 'core-varying.dts').samples
        data = (cls.root / 'xll-96.dts').read_bytes()
        n = len(data) // 3
        cls.high = tuple(data[i:i + n] for i in range(0, len(data), n))

    def invoke(self, *options, reject=False):
        result = subprocess.run([args.cli, *options], text=True, capture_output=True)
        self.assertEqual(result.returncode, int(reject), (options, result.stderr))
        return result.stderr if reject else rows(result.stdout)

    def reference(self, units, skip=0, drc=None):
        source, pcm = self.root / 'reference.dts', self.root / 'reference.f32'
        source.write_bytes(b''.join(units))
        pcm.unlink(missing_ok=True)
        command = [args.streams, 'decode', 'dts-mix', source, pcm, '--presentation', '0']
        if skip:
            command += ['--preroll', str(skip)]
        if drc is not None:
            command += ['--mix-drc', str(drc)]
        result = subprocess.run(command, text=True, capture_output=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        data = pcm.read_bytes()
        self.assertTrue(any(data))
        return data

    def render(self, path, expected, *options):
        dst = self.root / 'export.wav'
        self.invoke('render', path, *MIX, *options, '--target', '2.0', '--overwrite', '-o', dst)
        actual = wav_payload(dst)
        self.assertEqual(len(actual), len(expected))
        self.assertTrue(actual == expected, 'PCM differs from the selected intervals of the continuous mix')
        report = rows(dst.with_suffix('.wav.jsonl').read_text(encoding='utf-8'))
        self.assertEqual(report[-1]['exported_samples'], len(expected) // 8)
        return report

    def inspect(self, path, units, rate, *options, skip=0, groups=None, offsets=None, resampled=True,
                ticks=512, lowest=None):
        header, *frames, end = self.invoke('inspect', path, *MIX, *options)
        count, ahead = mix_timing(rate, ticks=ticks, lowest=lowest)
        if skip:
            self.assertEqual((header['xll_preroll_aus'], header['xll_preroll_samples']), (skip, skip * count))
        self.assertEqual(header['sample_rate'], rate)
        lookahead = ahead if resampled else 0
        self.assertEqual(header['exss_mix_lookahead_samples'], lookahead)
        if offsets is None:
            offsets = [sum(map(len, units[:i])) for i in range(len(units))]
        if groups is None:
            groups = (1,) * (len(units) - skip)
        self.assertEqual((len(frames), end['frames']), (len(groups), len(groups)))
        i = skip
        for frame, n in zip(frames, groups):
            self.assertEqual((frame['au'], frame['source_byte'], frame['access_unit_bytes']),
                             (i, offsets[i], sum(map(len, units[i:i + n]))))
            self.assertEqual((frame['start_sample'], frame['sample_count'], frame['sample_rate']),
                             (i * count, n * count, rate))
            self.assertEqual(frame['exss_mix_lookahead_samples'], lookahead)
            self.assertEqual(frame.get('exss_core_aus', 1), n)
            i += n
        self.assertEqual(i, len(units))
        return frames

    def voices(self, rate):
        fast = xll_parts(self.high, kind=17, buffered=False)
        sources = (self.low, fast) if rate == 48000 else (fast, self.low)
        # The first physical asset uses the other clock. AU 1 swaps order.
        return tuple(mix_au(pair, (None, Direct(61 if i == 0 else 49)), rates=(rate, 144000 - rate),
                            order=(1 - i % 2, i % 2), drc=(103, 139))
                     for i, pair in enumerate(zip(*sources)))

    def test_raw_and_drain(self):
        caps, = self.invoke('capabilities')
        self.assertTrue(caps['dts_exss_mix_resample'])
        src = self.root / 'mix.dts'
        for rate in (48000, 96000):
            # One AU is returned by finish alone. The long case also
            # crosses several byte-stream reads in the middle of payloads.
            for units in (self.voices(rate)[:1], self.voices(rate) * 4):
                with self.subTest(rate=rate, aus=len(units)):
                    src.write_bytes(b''.join(units))
                    opts = ('--dts-mix-drc', '37')
                    frames = self.inspect(src, units, rate, *opts)
                    self.assertTrue(all(f['exss_drc']['requested_percent'] == 37 for f in frames))
                    self.render(src, self.reference(units, drc=37), *opts)
        units = stereo_mix(self.low)
        src.write_bytes(b''.join(units))
        self.inspect(src, units, 48000, resampled=False)
        self.render(src, self.reference(units))

    def test_movie_clocks(self):
        src = self.root / 'movie.mp4'
        edits = ((41, 507), (904, 617))
        for rate in (48000, 96000):
            units = self.voices(rate)
            pcm = self.reference(units)
            factor = rate // 48000
            expected = b''.join(clip(pcm, a * factor, (a + n) * factor, 2) for a, n in edits)
            for fragmented in (False, True):
                with self.subTest(rate=rate, fragmented=fragmented):
                    data, offsets = mp4(units, edits, first_rate=144000 - rate, fragmented=fragmented)
                    src.write_bytes(data)
                    choices = self.invoke('tracks', src)[1]['dts_presentations']
                    self.assertEqual([p['sample_rate'] for p in choices], [rate, rate, 144000 - rate])
                    self.assertEqual(choices[0]['exss_mix_lookahead_samples'], 40 * factor)
                    frames = self.inspect(src, units, rate, offsets=offsets)
                    self.assertEqual([(f['packet'], f['packet_position'], f['packet_pts']) for f in frames],
                                     [(i, p, i * 512) for i, p in enumerate(offsets)])
                    self.render(src, expected)

    def test_three_clock_movie(self):
        # The first supplemental voice needs twice the output lookahead of the last one.
        # Both edits cross an AU boundary and the second includes the very last sample.
        src = self.root / 'three.mp4'
        edits = ((41, 507), (904, 632))
        for clock in CLOCKS:
            rate = 4 * clock
            with self.subTest(rate=rate):
                units = three_clock_mix(self.root, clock, (4, 1, 2))
                data, offsets = mp4(units, edits, first_rate=clock, fragmented=True)
                src.write_bytes(data)
                programme, = self.invoke('tracks', src)[1]['dts_presentations']
                self.assertTrue(programme['codec_supported'], programme)
                ticks, ahead = mix_timing(rate)
                self.assertEqual((programme['sample_rate'], programme['exss_mix_lookahead_samples']),
                                 (rate, ahead))
                frames = self.inspect(src, units, rate, offsets=offsets)
                for i, frame in enumerate(frames):
                    self.assertEqual((frame['packet_pts'], frame['exss_asset'], frame['exss_asset_mask']),
                                     (512 * i, 0, 7))
                    self.assertEqual(frame['exss_xll']['asset_mask'], 5)
                pcm = self.reference(units)
                self.assertEqual(len(pcm), len(units) * ticks * 8)
                self.render(src, b''.join(clip(pcm, a * 4, (a + n) * 4, 2) for a, n in edits))

    def test_quarter_rate_movie_edits(self):
        src = self.root / 'quarter.mp4'
        # Construction 21, 4096 samples per MA frame. The 48 kHz media
        # and movie clocks put both cuts between 12 kHz sample instants.
        ddts = pack('>IIIBIHB', 192000, 0, 0, 24, 3 << 30 | 21 << 25 | 31 << 18, 2, 0x80)
        edits = ((13, 1105), (1535, 1537))
        for rates, spans in (((12000, 192000), ((4, 280), (384, 768))),
                             ((192000, 12000), ((52, 4472), (6140, 12288)))):
            with self.subTest(rate=rates[0]):
                units = quarter_rate_mix(self.root, rates)
                track = Track(units, 1024, 192000, ddts, 48000, edits, fourcc=b'dtsh')
                data, offsets = movie(track, movie_clock=48000, fragmented=True, fragment_size=1)
                src.write_bytes(data)
                frames = self.inspect(src, units, rates[0], ticks=1024, lowest=12000, offsets=offsets[0])
                self.assertEqual([f['packet_pts'] for f in frames], [0, 1024, 2048])
                pcm = self.reference(units)
                self.render(src, b''.join(clip(pcm, a, b, 2) for a, b in spans))

    def snapshot_group(self, frame, units, i, rate):
        ticks, ahead = mix_timing(rate)
        with frame:
            info, meta = frame.info(), frame.dts_info()
            self.assertEqual((info.epoch, info.sequence, info.access_unit, info.source_byte_offset),
                             (37, i // 2, i, 123 + sum(map(len, units[:i]))))
            self.assertEqual((info.sample_rate, info.start_sample, info.sample_count),
                             (rate, i * ticks - 57, 2 * ticks))
            self.assertEqual((meta.exss_asset_mask, meta.exss_core_aus, meta.access_unit_bytes,
                              meta.exss_mix_lookahead_samples), (7, 2, sum(map(len, units[i:i + 2])), ahead))
            return b''.join(pack('<ff', *pair) for pair in zip(*frame.copy().planes))

    def test_handoff_without_original_clock(self):
        if not args.library:
            self.skipTest('requires Python host')
        # Both 48 kHz voices retire together. The 96 kHz pair has no
        # shared voice with the old segment to anchor the output clock.
        low, = xll_parts([(self.root / 'xll-stereo.dts').read_bytes()], kind=17, buffered=False)
        high = xll_parts(self.high, kind=17, buffered=False)
        masks = (3, 12, 12, 3, 12)
        units = [mix_au((low, low, part, part), (None, Direct(61), None, Direct(61)), masks=(mask,),
                        rates=(48000, 48000, 96000, 96000))
                 for part, mask in zip((high[0], high[0], high[1], high[2], high[2]), masks)]
        library = ooa.Library(args.library)
        options = dict(presentation='native_exss_mix_v1', exss_presentation=0, input_mode='access_unit')
        with library.dts_reader(**options) as reader:
            reader.preroll(units[0])
            with self.assertRaises(ooa.Error) as refused:
                reader.push(units[1])
            self.assertEqual(refused.exception.status_name, 'unsupported')
            reader.reset()
            with reader.push(units[1])[1] as frame:
                self.assertEqual((frame.info().sample_rate, frame.info().sample_count), (96000, 1024))

        def converted(run):
            # The pair contains identical copies. Doubling commutes exactly
            # with the FIR, independently for each uninterrupted run.
            return resample(iter_unpack('<ff', self.reference(run)), 96000, 48000)

        middle = list(iter_unpack('<ff', self.reference(units[3:4])))
        expected = converted(units[1:3]) + middle + converted(units[4:])
        with library.dts_reader(**options, exss_mix_resample=True) as reader:
            reader.preroll(units[0])
            self.assertEqual(reader.push(units[1]), (len(units[1]), None))
            branch = reader.clone(37)
        with branch:
            pcm = []
            for i, frame in enumerate(branch.decode(units[2:]), 1):
                with frame:
                    info, meta = frame.info(), frame.dts_info()
                    self.assertEqual((info.sample_rate, info.start_sample, info.sample_count),
                                     (48000, (i - 1) * 512, 512))
                    self.assertEqual((meta.exss_asset, meta.exss_asset_mask, meta.exss_mix_lookahead_samples),
                                     (0, 3, 0) if masks[i] == 3 else (2, 12, 40))
                    pcm.extend(zip(*frame.copy().planes))
            self.assertEqual(len(pcm), len(expected))
            tolerance = max(abs(x) for pair in expected for x in pair) * 1e-6
            for actual, reference in zip(pcm, expected):
                for x, y in zip(actual, reference):
                    self.assertAlmostEqual(x, y, delta=tolerance)

    def test_matrix_input_snapshot(self):
        if not args.library:
            self.skipTest('requires Python host')
        library = ooa.Library(args.library)
        ma = hd(self.root / 'ma-stereo.dts').samples
        units = matrix_programme(ma, (self.root / 'matrix-12000.xll').read_bytes(), 12000)
        expected = self.reference(units)
        # Fork while the XLL sync and the resampling lookahead are held.
        # Offer the remaining bytes in pieces shorter than an ExSS header.
        with library.dts_reader(presentation='native_exss_mix_v1', exss_presentation=0,
                                exss_mix_resample=True, source_byte_offset=123, start_sample=-57) as reader:
            prefix = units[0] + units[1][:7]
            self.assertEqual(reader.push(prefix), (len(prefix), None))
            with reader.clone(37) as branch:
                reader.reset()
                tail = b''.join(units[1:])[7:]
                chunks = (tail[i:i+7] for i in range(0, len(tail), 7))
                pcm = bytearray()
                for i, frame in enumerate(branch.decode(chunks)):
                    with frame:
                        info, meta = frame.info(), frame.dts_info()
                        self.assertEqual((info.epoch, info.access_unit, info.source_byte_offset, info.start_sample),
                                         (37, i, 123 + sum(map(len, units[:i])), 512 * i - 57))
                        self.assertEqual((meta.access_unit_bytes, meta.exss_mix_lookahead_samples),
                                         (len(units[i]), 160))
                        self.assertEqual(meta.exss_xll, ooa.dts.DtsExssXll(
                            3, int(i % 4 == 0), 2 if i % 4 < 2 else 0, 2 if i == 6 else 0))
                        pcm.extend(b''.join(pack('<ff', *pair) for pair in zip(*frame.copy().planes)))
                self.assertTrue(pcm == expected, 'snapshot differs from complete access units')

    def test_three_clock_snapshot(self):
        if not args.library:
            self.skipTest('requires Python host')
        library = ooa.Library(args.library)
        options = dict(presentation='native_exss_mix_v1', exss_presentation=0, exss_mix_resample=True,
                       input_mode='access_unit', source_byte_offset=123, start_sample=-57)
        for clock in CLOCKS:
            for factors in THREE_CLOCK_ORDERS:
                rate = clock * factors[0]
                with self.subTest(rate=rate), library.dts_reader(**options) as reader:
                    units = three_clock_mix(self.root, clock, factors, repeat=2, period=2)
                    # Keep a complete group waiting for lookahead and one fragment of
                    # the next group. Switch the original to an unfiltered stereo mix.
                    for unit in units[:3]:
                        self.assertEqual(reader.push(unit), (len(unit), None))
                    with reader.clone(37) as branch:
                        reader.reset()
                        packet = stereo_mix(self.low)[0]
                        used, frame = reader.push(packet)
                        with frame:
                            self.assertEqual((used, frame.dts_info().exss_mix_lookahead_samples), (len(packet), 0))
                        pcm = bytearray()
                        for end, unit in enumerate(units[3:], 4):
                            used, frame = branch.push(unit)
                            self.assertEqual(used, len(unit))
                            if end % 2:
                                self.assertIsNone(frame)
                            else:
                                pcm.extend(self.snapshot_group(frame, units, end - 4, rate))
                        pcm.extend(self.snapshot_group(branch.finish(), units, len(units) - 2, rate))
                        self.assertIs(branch.finish(), ooa.END)
                    flat = three_clock_mix(self.root, clock, factors, repeat=2)
                    self.assertTrue(pcm == self.reference(flat), 'snapshot differs from the continuous mix')

    def test_delayed_group_diagnostic(self):
        # AU 0 is held. The invalid scale in AU 2 is evaluated only
        # after the next Core group, starting at AU 1, is assembled.
        src = self.root / 'broken.mp4'
        slow = alignment_parts(self.low[:2], 2, kind=19, mix=True)
        fast = xll_parts(self.high, kind=17, buffered=False)
        group = tuple(mix_au(pair, (None, Direct(scale)), rates=(48000, 96000))
                      for pair, scale in zip(zip(slow, fast[1:]), (61, 62)))
        data, offsets = mp4(self.voices(48000)[:1] + group, (), first_rate=96000, fragmented=True)
        src.write_bytes(data)
        error = self.invoke('inspect', src, *MIX, reject=True)
        diagnostic, = rows(error.splitlines()[0])
        self.assertEqual((diagnostic['au'], diagnostic['sample'], diagnostic['byte']), (1, 512, offsets[1]))

    def test_matroska_codec_delay(self):
        # Three samples at 96 kHz are exactly 31,250 ns. The same
        # programme can declare either asset's clock in the track header.
        src, schedule = self.root / 'delay.mkv', self.root / 'ranges.txt'
        schedule.write_text('1011 29\n0 47\n', encoding='ascii')
        # The two short delays round to zero at 48 kHz and one at 96 kHz.
        for rate, delays in ((96000, ((8000, 1), (10417, 1), (31250, 3), (52083, 5))),
                             (48000, ((10000, 0), (30000, 1)))):
            units = self.voices(rate)
            pcm = self.reference(units)
            for track in (48000, 96000):
                for ns, samples in delays:
                    entry = mkv_entry(2, track, codec_delay_ns=ns)
                    src.write_bytes(matroska_tracks([entry], [(1, 0, units, 0, 'ebml', 32)]))
                    trimmed = pcm[samples * 8:]
                    with self.subTest(track=track, rate=rate, ns=ns, mode='sequential'):
                        self.render(src, trimmed)
                    with self.subTest(track=track, rate=rate, ns=ns, mode='ranges'):
                        expected = clip(trimmed, 1011, 1040, 2) + clip(trimmed, 0, 47, 2)
                        report = self.render(src, expected, '--ranges', schedule)
                        self.assertEqual(report[0]['edited_samples'], len(trimmed) // 8)

    def test_laced_inheritance(self):
        src = self.root / 'lace.mkv'
        # Both layers omit static fields from AU 1 onward. A lace can
        # contain multiple AUs. Block padding reaches into an earlier lace.
        for rate in (48000, 96000):
            fast = xll_parts(self.high, kind=17, buffered=False)
            sources = (self.low, fast) if rate == 48000 else (fast, self.low)
            units = []
            for i, (a, b) in enumerate(zip(*sources)):
                first = mix_au((a,), (None,), masks=(1,), rates=(rate,))
                second = substream((b,), (Direct(61),), (1, 1), rates=(144000 - rate,))
                units.append(first + second if not i else omit_static(first) + omit_static(second))
            pcm = self.reference(units)
            for trim in (-14, 14):
                with self.subTest(rate=rate, trim=trim):
                    lace = (units[0] + units[1], units[2])
                    src.write_bytes(matroska_tracks([mkv_entry(2)], [(1, 0, lace, trim * 1000000, 'ebml', 32)]))
                    programme = self.invoke('tracks', src)[0]['dts_presentations'][0]
                    self.assertTrue(programme['codec_supported'], programme)
                    frames = self.inspect(src, units, rate)
                    self.assertEqual([(f['packet'], f['packet_offset']) for f in frames],
                                     [(0, 0), (0, len(units[0])), (1, 0)])
                    self.assertEqual([f['exss_asset_mask'] for f in frames], [0x101] * 3)
                    cut = abs(trim) * rate // 1000
                    self.render(src, pcm[cut * 8:] if trim < 0 else pcm[:-cut * 8])

    def test_split_core_and_preroll(self):
        # The 96 kHz MA asset waits one AU. Its 48 kHz Core cannot fill
        # that interval, so only preroll or an edit can omit it. The first
        # output begins inside a two-AU group. The following groups differ.
        cores = (self.low * 3)[:8]
        slow = tuple(part for begin, period in ((0, 2), (2, 4), (6, 2))
                     for part in alignment_parts(cores[begin:begin + period], period, kind=19, mix=True))
        fast = xll_parts(hd(self.root / 'ma-96000.dts', repeat=3).samples[:8])
        units = tuple(mix_au(pair, (None, Direct(61)), rates=(48000, 96000)) for pair in zip(slow, fast))
        pcm = self.reference(units, skip=1)
        src = self.root / 'group.dts'
        src.write_bytes(b''.join(units))
        self.invoke('inspect', src, *MIX, reject=True)
        self.inspect(src, units, 48000, START, skip=1, groups=(1, 4, 2))
        self.render(src, pcm, START)
        src = self.root / 'groups.mp4'
        for begin in (511, 543):
            # Only the second edit can include the final sample of the
            # preroll AU. The first and last edits share the same media.
            late = (2179, 1843)
            edits = (late, (begin, 900), late)
            data, offsets = mp4(units, edits, fragmented=True)
            src.write_bytes(data)
            programme = self.invoke('tracks', src)[1]['dts_presentations'][0]
            self.assertTrue(programme['codec_supported'], programme)
            self.assertEqual(programme.get('dts_start_option'), START if begin < 512 else None)
            opts = (START,) if begin < 512 else ()
            if opts:
                self.invoke('inspect', src, *MIX, reject=True)
            self.inspect(src, units, 48000, *opts, skip=1, groups=(1, 4, 2), offsets=offsets)
            expected = b''.join(clip(pcm, max(0, a - 512), a + n - 512, 2) for a, n in edits)
            report = self.render(src, expected, *opts)
            # Source coordinates retain the AU clock even after preroll.
            starts = {w['output_sample']: w['source_sample'] for row in report for w in row.get('written', ())}
            self.assertEqual((starts[0], starts[late[1]], starts[len(expected) // 8 - late[1]]),
                             (late[0], max(512, begin), late[0]))

    def test_two_lossless_clocks(self):
        # Both XLL queues acquire their first frame at AU 1.
        low = xll_parts([(self.root / 'xll-stereo.dts').read_bytes()] * 3, kind=17)
        high = xll_parts(self.high, kind=17)
        units = tuple(mix_au(pair, (None, Direct(61)), rates=(96000, 48000)) for pair in zip(high, low))
        src = self.root / 'both.mkv'
        src.write_bytes(matroska_tracks([mkv_entry(2)], [(1, 0, units, 0, 'xiph', 32)]))
        programme = self.invoke('tracks', src)[0]['dts_presentations'][0]
        self.assertEqual(programme['probe'], 'first_lossless_access_unit')
        initial, *rest = self.inspect(src, units, 96000)
        self.assertTrue(initial['xll_muted'])
        self.assertFalse(any(frame['xll_muted'] for frame in rest))
        self.inspect(src, units, 96000, START, skip=1)
        pcm = self.reference(units)
        self.render(src, pcm)
        self.render(src, pcm[1024 * 8:], START)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('streams', type=Path)
    parser.add_argument('fixture', type=Path)
    parser.add_argument('--cli', type=Path, required=True)
    parser.add_argument('--library', type=Path)
    parser.add_argument('--python-dir', type=Path)
    args, tests = parser.parse_known_args()
    if args.library:
        from python_wrapper_tests import preload_sanitizer
        preload_sanitizer(str(args.library))
        sys.path.insert(0, str(args.python_dir))
        import ooa
    unittest.main(argv=[__file__, *tests])
