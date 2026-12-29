# SPDX-License-Identifier: Apache-2.0
"""Full-channel MP4 sample boundaries, track selection and coded-order PCM."""
import argparse
from array import array
from binascii import crc_hqx
from dataclasses import replace
import json
from pathlib import Path
from struct import pack, pack_into
import subprocess
import sys
import tempfile
import unittest

import dts_ace as ace
from dts_mp4_fixture import Track, mp4, pcm_track


def description(mask):
    # TS 103 491 Table B-2. One presentation, 1024 samples, 48 kHz,
    # 2048-byte maximum payload, representation 0, no presentation tag.
    return pack('>BBIBB', 1, 0, mask, 0x80, 0)


def track(samples, mask, clock=None, *, profile=2, rate=48000):
    if clock is None:
        clock = rate
    # F.3.3 permits the other base clock and a larger payload budget.
    udts = description(mask) if profile == 2 else pack('>BBIBB', 5, 0x40, mask, (rate == 48000) << 7, 0)
    return Track(samples, ace.N * clock // rate, rate, udts,
                 clock, fourcc=b'dtsx' if profile == 2 else b'dtsy', waveforms=bin(mask).count('1'))


def pair(stereo=True, *, rate=48000):
    return (ace.frame(ace.spectral(stereo, False), stereo, rate=rate),
            ace.frame(ace.spectral(stereo, True), stereo, sync=False))


class AceMovies(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.movie = Path(tmp.name) / 'mix.mp4'
        self.audio = Path(tmp.name) / 'mix.f32le'

    def invoke(self, action, stream, *options, reject=False):
        args = [tool, action, 'dts-ace', self.movie]
        if action == 'decode':
            args.append(self.audio)
        result = subprocess.run([*args, '--coded-stream', str(stream), *options], capture_output=True)
        self.assertEqual(result.returncode, int(reject), (action, stream, result.stderr))
        if reject:
            self.assertFalse(self.audio.exists())
            return result.stderr.decode()
        return list(map(json.loads, result.stdout.splitlines()))

    def reject(self, movie, stream=0):
        self.movie.write_bytes(movie)
        self.invoke('inspect', stream, reject=True)
        self.invoke('decode', stream, reject=True)

    def check_track(self, source, stream, positions, cut):
        raw = b''.join(source.samples)
        reports = self.invoke('inspect', stream)
        self.assertEqual([row['source_byte'] for row in reports], positions)
        expected = ace.inspect(tool, raw)
        self.assertEqual(len(expected), len(positions))
        for row, au in zip(reports, expected):
            # offset counts only bytes in the selected elementary stream.
            self.assertEqual({key: row[key] for key in au}, au)
        info, pcm = ace.decode(tool, raw)
        if sys.byteorder == 'big':
            pcm.byteswap()
        reference = pcm.tobytes()
        self.assertEqual(len(reference), source.waveforms * len(positions) * ace.N * 4)
        for start in (0, cut):
            options = ['--preroll', str(start)] if start else []
            summary, = self.invoke('decode', stream, *options)
            self.assertEqual(summary['udts_channel_mask'], int.from_bytes(source.udts[2:6], 'big'))
            for key in ('channels', 'sample_rate', 'speakers', 'declared_positions'):
                self.assertEqual(summary[key], info[key])
            self.assertEqual(summary.get('stream_order'), info.get('stream_order'))
            self.assertEqual(summary.get('preroll_units', 0), start)
            self.assertEqual(summary['access_units'], len(positions) - start)
            self.assertEqual(summary['frames'], (len(positions) - start) * ace.N)
            self.assertTrue(self.audio.read_bytes() == reference[start * source.waveforms * ace.N * 4:],
                            f'PCM differs from elementary stream {stream}, cut {start}')
            self.audio.unlink()

    def test_interleaved_coded_order(self):
        # The leading PCM track occupies index 0. A partial edit on the
        # second track must leave the coded samples and their timing intact.
        tracks = [pcm_track(), replace(track(pair(False) * 2, 1, 96000), edits=((1024, 2880),)),
                  track(pair() * 2, 6), track(ace.static_frames(), 6),
                  track(ace.rem_frames(compat=True, loudness=True), 0x3f)]
        for pairs, mask in ((2, 0x3f), (3, 0x7a7), (4, 0x0180a03f)):
            tracks.append(track((ace.surround(pairs, False), ace.surround(pairs, True)) * 2, mask))
        for pairs, mask in ((0, 6), (1, 0x3f), (3, 0x0180a03f)):
            tracks.append(track((ace.split_pair(pairs, False), ace.split_pair(pairs, True)) * 2, mask))
        for opts in (dict(co64=True), dict(fragmented=True, fragment_size=2, sync='first')):
            movie, positions = mp4(*tracks, **opts)
            self.movie.write_bytes(movie)
            for stream in range(1, len(tracks)):
                with self.subTest(stream=stream, mode=opts):
                    self.check_track(tracks[stream], stream, positions[stream], 1)
            self.reject(movie, 0)
            self.reject(movie, len(tracks))

    def test_invalid_sibling_preserves_index(self):
        valid = track(pair(), 6)
        wrong_duration = replace(valid, ticks=ace.N + 1)
        for fragmented in (False, True):
            with self.subTest(fragmented=fragmented):
                # B.3.2 permits a predictive AU in a separate mdat when unfragmented.
                movie, positions = mp4(wrong_duration, valid, fragmented=fragmented,
                                       separate_mdats=not fragmented)
                self.reject(movie, 0)
                self.check_track(valid, 1, positions[1], 1)
                self.invoke('decode', 1, '--preroll', '2', reject=True)

    def test_profile_three_coded_order(self):
        # Keep the leading sync AU even when an edit starts in the prediction.
        tracks = [replace(track(pair(rate=rate) * 2, 6, 2 * rate, profile=3, rate=rate),
                          edits=((2100, 2800),)) for rate in (44100, 48000)]
        for fragmented in (False, True):
            movie, offsets = mp4(pcm_track(), *tracks, fragmented=fragmented, fragment_size=2)
            self.movie.write_bytes(movie)
            for stream, source in enumerate(tracks, 1):
                with self.subTest(rate=source.rate, fragmented=fragmented):
                    self.check_track(source, stream, offsets[stream], 1)

    def test_profile_three_full_mix_conflicts(self):
        first, second = pair()
        good = track((first, second), 6, profile=3)
        bad_crc = bytearray(first)
        bad_crc[4] ^= 2  # Flip the mix flag without updating its CRC.
        packed = bytearray(first)
        packed[7] ^= 0x40  # Table 4-2 type 0x03 carries two ACE frames.
        pack_into('>H', packed, 9, crc_hqx(packed[:9], 0xffff))
        # Keep sample durations consistent with each mutated udts. A
        # general mix may use other durations and share its waveforms.
        cases = {
            'bad directory': replace(good, samples=(bytes(bad_crc), second)),
            'different chunk type': replace(good, samples=(bytes(packed), second)),
            'two presentations': replace(good, udts=b'\x05\x41' + good.udts[2:]),
            'non-main stream': replace(good, udts=good.udts[:-1] + b'\x80'),
            'waveform count': replace(good, waveforms=1),
            'duration': replace(good, ticks=512, udts=b'\x04' + good.udts[1:]),
            'multiplier': replace(good, udts=good.udts[:6] + b'\xa0\0'),
            'clock': track((first, second), 6, profile=3, rate=44100),
            'changed roles': replace(good, samples=(first, second, ace.frame(ace.spectral(True, False), True, mask=4))),
        }
        for name, broken in cases.items():
            with self.subTest(case=name):
                self.reject(mp4(broken, fragmented=True)[0])

    def test_mapped_fragment_after_preroll(self):
        source = track((ace.surround(2, False), ace.surround(2, True)) * 2, 0x3f)
        movie, _ = mp4(pcm_track(), source, fragmented=True, fragment_size=2)
        self.movie.write_bytes(movie)
        coded = 'LFE,FC,Ls,Rs,FL,FR'
        summary, = self.invoke('decode', 1, '--ace-source-order', coded, '--preroll', '2')
        self.assertEqual(summary['speakers'], ['FC', 'FL', 'FR', 'Ls', 'Rs', 'LFE'])
        _, reference = ace.decode(tool, b''.join(source.samples), preroll=2, source_order=coded)
        if sys.byteorder == 'big':
            reference.byteswap()
        self.assertTrue(self.audio.read_bytes() == reference.tobytes())

    def test_movie_timeline_repeats_and_empty_edits(self):
        # The media clock runs at twice the PCM clock. Edits begin halfway
        # between samples, replay the drained AU, and leave gaps at both ends.
        units = (ace.surround(4, False), ace.surround(4, True)) * 2
        entry = replace(track(units, 0x0180a03f, 96000),
                        edits=((-1, 7), (6143, 1024), (111, 31), (6143, 1024), (-1, 4)))
        for fragmented, order in ((False, ()), (True, ('--ace-source-order', '_,_,TBL,_,_,TFR,Ls,_,_,_'))):
            with self.subTest(fragmented=fragmented):
                self.movie.write_bytes(mp4(entry, movie_clock=48000, fragmented=fragmented, fragment_size=2)[0])
                coded, = self.invoke('decode', 0, *order, '--timeline', 'coded')
                raw = self.audio.read_bytes()
                self.audio.unlink()
                self.assertEqual(coded['frames'], 4096)
                frame = 10 * 4
                last = raw[3072*frame:]
                expected = bytes(7*frame) + last + raw[56*frame:87*frame] + last + bytes(4*frame)
                movie, = self.invoke('decode', 0, *order, '--timeline', 'movie')
                self.assertEqual((movie['timeline'], movie['decoded_access_units'], movie['access_units'],
                                  movie['empty_edit_frames'], movie['frames']), ('movie', 4, 2, 11, 2090))
                self.assertEqual(movie['binding'], 'external' if order else 'partial')
                self.assertEqual(self.audio.read_bytes(), expected)
                self.audio.unlink()

        # Manual preroll changes the sample origin used by the edit list.
        result = subprocess.run([tool, 'decode', 'dts-ace', self.movie, self.audio, '--coded-stream', '0',
                                 '--timeline', 'movie', '--preroll', '1'], capture_output=True)
        self.assertEqual(result.returncode, 2)
        self.assertFalse(self.audio.exists())

        # An edit beyond the last media tick only invalidates movie output.
        outside = replace(entry, edits=((8192, 1),))
        self.movie.write_bytes(mp4(outside, movie_clock=48000)[0])
        self.invoke('decode', 0, '--timeline', 'movie', reject=True)
        coded, = self.invoke('decode', 0)
        self.assertEqual(coded['frames'], 4096)

    def test_ambiguous_metadata(self):
        for fragmented in (False, True):
            with self.subTest(fragmented=fragmented):
                self.check_ambiguous(fragmented)

    def check_ambiguous(self, fragmented):
        for unit, planes, candidates in ace.ambiguous_layouts():
            for index, (mask, declared, order, loudness, q15) in enumerate(candidates):
                with self.subTest(mask=hex(mask)):
                    self.movie.write_bytes(mp4(track((unit,), mask), fragmented=fragmented)[0])
                    row, = self.invoke('inspect', 0)
                    self.assertEqual(row['declared_speakers'], declared)
                    self.assertEqual(row['object_gain'], q15 / 32768)
                    codes = [m['measurements'][0]['loudness_code'] for m in row['uhd_static_metadata']]
                    self.assertEqual(codes, [] if loudness is None else [loudness])
                    default = 'unique' if len(planes) == 1 else 'partial'
                    for binding, output in ((default, order), ('external', declared)):
                        options = ['--ace-source-order', ','.join(order)] if binding == 'external' else []
                        summary, = self.invoke('decode', 0, *options)
                        self.assertEqual(summary['declared_speakers'], declared)
                        self.assertEqual(summary['binding'], binding)
                        self.assertEqual(summary['speakers'], None if binding == 'partial' else output)
                        pcm = array('f', self.audio.read_bytes())
                        self.audio.unlink()
                        if sys.byteorder == 'big':
                            pcm.byteswap()
                        for i, role in enumerate(output):
                            ace.compare(pcm[i::len(planes)], planes[order.index(role)], role)

                    # The other interpretation has a valid source order
                    # on its own but conflicts with this track's udts.
                    other = candidates[1 - index][2]
                    self.invoke('decode', 0, '--ace-source-order', ','.join(other), reject=True)
            # A same-size mask describing neither candidate cannot resolve the prefix.
            wrong = {1: 0x02000000, 2: 0x30, 9: 0x00061987}[len(planes)]
            self.reject(mp4(track((unit,), wrong), fragmented=fragmented)[0])

    def test_rear_height_and_lower_front(self):
        # Table 7-28 groups a pair. Table B-5 addresses the two speakers separately.
        for group, mask, names, coords in (
            (0x4000, 0x00400000, ['TBC'], [(180, 45)]),
            (0x10000, 0x02000000, ['BFC'], [(0, -30)]),
            (0x20000, 0x0c000000, ['BFL', 'BFR'], [(45, -30), (-45, -30)]),
        ):
            stereo = len(names) == 2
            payload = ace.spectral(stereo, False)
            unit = ace.frame(payload, stereo, mask=group)
            with self.subTest(speakers=names):
                info, raw = ace.decode(tool, unit, source_order=','.join(names))
                self.assertEqual(info['speakers'], names)
                self.assertEqual(info['declared_positions'],
                                 [dict(azimuth=a, elevation=e) for a, e in coords])
                self.assertEqual(raw, ace.decode(tool, ace.frame(payload, stereo))[1])
                source = track((unit,) * 2, mask)
                movie, positions = mp4(source, fragmented=True, sync=False)
                self.movie.write_bytes(movie)
                self.check_track(source, 0, positions[0], 1)
                self.reject(mp4(track((unit,), 6 if stereo else 1))[0])

    def test_explicit_mask_keeps_track_evidence(self):
        # Both masks are valid readings of the same two-mono AU.
        unit, _, choices = list(ace.ambiguous_layouts())[1]
        for mask, names, _, _, _ in choices:
            other = next(row[0] for row in choices if row[0] != mask)
            self.movie.write_bytes(mp4(track((unit,), mask), fragmented=True)[0])
            for action in ('inspect', 'decode'):
                error = self.invoke(action, 0, '--ace-channel-mask', str(other), reject=True)
                self.assertIn('invalid_ace_channel_mask_mismatch', error)
                result, = self.invoke(action, 0, '--ace-channel-mask', str(mask))
                self.assertEqual(result['declared_speakers'], names)
            expected = self.audio.read_bytes()
            self.audio.unlink()

            # A standalone copy can retain the external declaration
            # without taking a position on the two unknown coded slots.
            self.movie.write_bytes(unit)
            options = ['--ace-channel-mask', str(mask)]
            row = json.loads(subprocess.check_output([tool, 'inspect', 'dts-ace', self.movie, *options]))
            self.assertEqual((row['binding'], row['declared_speakers']), ('partial', names))
            command = [tool, 'decode', 'dts-ace', self.movie, self.audio]
            subprocess.check_output([*command, *options])
            self.assertEqual(self.audio.read_bytes(), expected)
            self.audio.unlink()
            for missing in ([], ['--ace-channel-mask', '0']):
                result = subprocess.run([*command, *missing], capture_output=True)
                self.assertNotEqual(result.returncode, 0)
                self.assertFalse(self.audio.exists())

    def test_same_size_masks_and_late_switch(self):
        # The two pairs share speaker role names, with 45 vs 60 degrees of elevation.
        first, second = [ace.frame(ace.spectral(True, False), True, mask=m)
                         for m in (0x20, 0x40000)]
        for unit, mask, other in ((first, 0xa000, second), (second, 0x30000000, first)):
            good = track((unit,) * 3, mask)
            movie, positions = mp4(good, fragmented=True, separate_mdats=True, sync=False)
            self.movie.write_bytes(movie)
            self.check_track(good, 0, positions[0], 2)
            self.reject(mp4(replace(good, samples=(other,)))[0])
            # Two valid AUs yield PCM before the changed sync header. The
            # worker must roll back an already partially written output.
            self.reject(mp4(replace(good, samples=(unit, unit, other)), fragmented=True)[0])

    def test_diagnostics_identify_physical_sample(self):
        # The first two AUs prime synthesis and deliver PCM. The third
        # starts at byte 44 in the track, elsewhere in each container.
        sync, pred = pair()
        bad_crc = bytearray(sync)
        bad_crc[10] ^= 1
        actions = ('inspect', 'decode')
        cases = ((bytes(bad_crc), 'dts_uhd_ftoc_crc', actions),
                 (ace.frame(ace.spectral(True, False), True, mask=4, set_code='10'),
                  'invalid_ace_channel_mask_mismatch', actions),
                 (ace.frame(b'\x80', True, set_code='10'), 'short_ace_payload', ('decode',)))
        for fragmented in (False, True):
            for broken, code, commands in cases:
                data, offsets = mp4(pcm_track(), track((sync, pred, broken), 6),
                                    fragmented=fragmented, fragment_size=2)
                self.movie.write_bytes(data)
                for action in commands:
                    with self.subTest(fragmented=fragmented, action=action, code=code):
                        error = self.invoke(action, 1, reject=True)
                        self.assertEqual(error.splitlines()[-1], f'byte {offsets[1][2]}: {code}')

    def test_conflicts(self):
        sync, pred = pair()
        valid = track((sync, pred), 6)
        wrong_rate = ace.frame(ace.spectral(True, False), True, rate=44100)
        cases = {
            'two AUs in one sample': replace(valid, samples=(sync + pred,)),
            'sample ends one byte late': replace(valid, samples=(sync + pred[:1], pred[1:])),
            'sample ends one byte early': replace(valid, samples=(sync[:-1], sync[-1:] + pred)),
            'truncated last sample': replace(valid, samples=(sync, pred, pred[:-1])),
            'wrong time base': replace(valid, clock=90000),
            'predictive start': replace(valid, samples=(pred, sync)),
            'waveform count': replace(valid, waveforms=1),
            'different speaker pair': replace(valid, udts=description(0x18)),
            'rate disagrees with payload': replace(valid, samples=(wrong_rate,)),
            'different presentation': replace(valid, udts=description(6)[:6] + b'\x84\0'),
            'two presentations': replace(valid, udts=b'\x01\x01' + description(6)[2:]),
            'different profile': replace(valid, fourcc=b'dtsy', udts=bytes.fromhex('0540000000009800')),
        }
        for name, broken in cases.items():
            with self.subTest(case=name):
                self.reject(mp4(broken)[0])
        for fragmented in (False, True):
            # Implicit all-sync declarations conflict with the predictive AU.
            self.reject(mp4(valid, fragmented=fragmented, sync=False)[0])
            data, _ = mp4(valid, fragmented=fragmented)
            self.reject(data.replace(b'mdat', b'free', 1))
        self.reject(mp4(valid, fragmented=True, fragment_size=1)[0])
        self.reject(mp4(valid, fragmented=True, separate_mdats=True)[0])
        data, _ = mp4(replace(valid, samples=pair() * 2), fragmented=True, fragment_size=2)
        pack_into('>Q', data, data.rindex(b'tfdt') + 8, 2 * ace.N + 1)
        self.reject(data)

    def test_androidx(self):
        if not androidx:
            self.skipTest('optional AndroidX elementary stream')
        data = androidx.read_bytes()
        rows = ace.inspect(tool, data)
        self.assertEqual([i for i, row in enumerate(rows) if row['sync']], [0, 93, 187])
        samples = tuple(data[r['offset']:r['offset'] + r['bytes']] for r in rows)
        source = track(samples, 0x0180a03f)
        _, decoded = ace.decode(tool, data, prediction='unary21', refinement='per-bin-tail',
                                partition='centered', masking='envelope')
        if sys.byteorder == 'big':
            decoded.byteswap()
        for fragmented in (False, True):
            movie, positions = mp4(pcm_track(), source, fragmented=fragmented, fragment_size=187)
            self.movie.write_bytes(movie)
            self.check_track(source, 1, positions[1], 93)
            options = ('--ace-masking', 'envelope', '--ace-prediction', 'unary21',
                       '--ace-refinement', 'per-bin-tail', '--ace-partition', 'centered')
            self.invoke('decode', 1, *options)
            self.assertTrue(self.audio.read_bytes() == decoded.tobytes())
            self.audio.unlink()

            # Rebuild the history from the preceding sync AU. AU 166
            # requires the unsplit quotas established in AU 164.
            suffix = track(samples[93:], 0x0180a03f)
            self.movie.write_bytes(mp4(suffix, fragmented=fragmented, fragment_size=187-93)[0])
            self.invoke('decode', 0, *options, '--preroll', str(166-93))
            self.assertTrue(self.audio.read_bytes() == decoded[166 * 10 * ace.N:].tobytes())
            self.audio.unlink()

        # Rebuild the final sync group on its own. The model-4 allocation
        # starts from zero, independently of the preceding masking estimates.
        final = track(samples[187:], 0x0180a03f)
        for mode in ('component', 'centered'):
            _, expected = ace.decode(tool, b''.join(final.samples), prediction='unary21',
                                     refinement='per-bin-tail', partition=mode)
            if sys.byteorder == 'big':
                expected.byteswap()
            for fragmented in (False, True):
                self.movie.write_bytes(mp4(final, fragmented=fragmented, fragment_size=47)[0])
                self.invoke('decode', 0, '--ace-prediction', 'unary21', '--ace-refinement', 'per-bin-tail',
                            '--ace-partition', mode, '--preroll', '3')
                self.assertTrue(self.audio.read_bytes() == expected[3*10*ace.N:].tobytes())
                self.audio.unlink()


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tool')
    parser.add_argument('--androidx', type=Path, help='optional demuxed AndroidX DTS-UHD sample')
    args = parser.parse_args()
    tool, androidx = args.tool, args.androidx
    unittest.main(argv=[sys.argv[0]])
