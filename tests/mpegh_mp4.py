# SPDX-License-Identifier: Apache-2.0
"""Single-stream MPEG-H samples in ordinary and fragmented MP4."""
import json
from pathlib import Path
from struct import pack
import subprocess
import sys
import tempfile
import unittest

from coded_mp4_fixture import MovieTest, box, full, movie, streams_command, words
from fixtures import mpegh_bed as bed, mpegh_hoa as hoa, mpegh_oam as oam
from fixtures.mpegh_downmix import escaped
from fixtures.mpegh_fd import align, bits


def packet(kind, payload, label=1):
    fields = escaped(kind, (3, 8, 8)) + escaped(label, (2, 8, 32)) + escaped(len(payload), (11, 24, 24))
    return int(fields, 2).to_bytes(len(fields) // 8, 'big') + payload


# Self-authored 48 kHz stereo configuration and scene, with group 4 and preset 2.
STEREO = bytes.fromhex('0b190080020200')
CFG = packet(1, STEREO)
SCENE = packet(3, bytes.fromhex('c1c084d80c06000111c0248008'))
SYNC = packet(6, b'\xa5', 0)
BUFFER = packet(14, b'\0')
TRIM = packet(17, b'\xa0\x60')
IFRAME = packet(2, b'\x80')  # Independence flag only, no audio decoding.
NEXT = packet(2, b'\0')
FIRST = SYNC + CFG + SCENE + BUFFER + TRIM + IFRAME
MHAC = box(b'mhaC', bytes([1, 11, 2, 0, len(STEREO)]) + STEREO)
ROLL_CONFIG = bytes.fromhex('0b1900800216602000')
ROLL_AU = bytes.fromhex('c1d216320100042cc04001200050002b')
ROLL_MHAC = box(b'mhaC', bytes([1, 11, 2, 0, len(ROLL_CONFIG)]) + ROLL_CONFIG)


# Active left/right PCM, signal IDs 37 and 5. The gain mode in
# PCMCONFIG selects a per-packet attenuation code before pcmVarFrameSize.
EARCON_INFO = packet(19, bytes.fromhex('034ab0010ab008'), 2049)
EARCON_CONFIG = packet(20, bytes.fromhex('0218c942aec0'), 2049)
EARCON_LAST = packet(17, b'\x80\0', 2049)


def earcon_pcm(frames, attenuation=96, pair='80007fff'):
    header = f'{1:07b}{37:07b}{5:07b}{attenuation:08b}{frames:016b}'
    return packet(21, align(header + bits(bytes.fromhex(pair)) * frames), 2049)


def fixed_earcon(frames, attenuation, pair, *, keep=None):
    # A/342-3:2025-07 uses the nominal frame size in PCMCONFIG. The last
    # packet still transmits all samples, including those trimmed at the end.
    size = {1024: '010', 2048: '011'}.get(frames, f'101{frames:016b}')
    config = align(f'{1:07b}0{3:05b}000{size}{37:07b}{5:07b}{93:08b}10')
    end = b'' if keep is None else packet(17, pack('>H', 0x8000 + frames - keep), 2049)
    header = f'{1:07b}{37:07b}{5:07b}{attenuation:08b}'
    pcm = align(header + bits(bytes.fromhex(pair)) * frames)
    return EARCON_INFO + packet(20, config, 2049) + end + packet(21, pcm, 2049)


def wrap(*samples, codec=b'mhm1', boxes=b'', ticks=None, **options):
    return movie(samples, ticks or [1024] * len(samples), codec, boxes, scale=48000, **options)


def append_fragment(data, sample, *, sync=True):
    header = full(b'tfhd', words(7, 1024, len(sample), 0 if sync else 0x10000), 0x20038)

    def moof(offset):
        run = full(b'trun', words(1, offset), 1)
        return box(b'moof', full(b'mfhd', words(2)) + box(b'traf', header + run))

    prefix = data + moof(len(moof(0)) + 8)
    return prefix + box(b'mdat', sample), len(prefix) + 8


class MhmMovies(MovieTest):
    format_name = 'mpegh'

    def test_coded_order(self):
        for fmt in ('mhas', 'mpegh'):
            reference = self.inspect(FIRST + NEXT, fmt=fmt, stream=None)
            for start, boxes in [(None, b''), ((1 << 35) + 17, MHAC)]:
                data, pos = wrap(FIRST, NEXT, ticks=[928, 1024], boxes=boxes, sync=[True, False], start=start)
                rows = self.inspect(data, fmt=fmt)
                self.assertEqual(len(rows), len(reference))
                for row, raw in zip(rows, reference):
                    self.assertEqual({key: row[key] for key in raw}, raw)
                    self.assertEqual(row['packet_file_offset'], pos + raw['offset'])
                    first = raw['offset'] < len(FIRST)
                    self.assertEqual(row['mp4_offset'], pos if first else pos + len(FIRST))
                    self.assertEqual(row['mp4_bytes'], len(FIRST if first else NEXT))
                    self.assertEqual(row['mp4_sync'], first)
                    self.assertEqual(row['decode_time'], (start or 0) + (0 if first else 928))
                    self.assertEqual((row['duration'], row['timescale']), (928 if first else 1024, 48000))
                    self.assertEqual(row.get('mhac_profile_level'), 11 if boxes else None)
                    self.assertEqual(row.get('mhac_reference_layout'), 2 if boxes else None)
                if fmt == 'mpegh':
                    self.assertEqual(rows[-2]['truncation']['samples'], 96)
                    self.assertNotIn('truncation', rows[-1])
                    self.assertEqual(rows[-1]['scene_offset'], len(SYNC + CFG))

    def extract_earcons(self, data, *, stream=1, reject=False, timeline=None, inspect=False):
        with tempfile.TemporaryDirectory() as tmp:
            source, target = Path(tmp) / 'input', Path(tmp) / 'output.s16le'
            source.write_bytes(data)
            args = [*streams_command(self.tool), 'inspect' if inspect else 'extract', 'mpegh-earcon', source]
            if not inspect:
                args.append(target)
            if stream is not None:
                args += ['--coded-stream', str(stream)]
            if timeline:
                args += ['--timeline', timeline]
            result = subprocess.run(args, capture_output=True)
            self.assertEqual(result.returncode, int(reject), result.stderr)
            if reject:
                self.assertFalse(target.exists())
                self.assertFalse(result.stdout)
                return
            if inspect:
                return list(map(json.loads, result.stdout.splitlines()))
            return json.loads(result.stdout), target.read_bytes()

    def test_earcon_programme_and_movie(self):
        from mpegh_fd_cli import GAINS, initial, frame
        # A hidden AudioPreRoll, a whole discarded AU, then two cues.
        # The first sequence spans head and tail trims and changes gain.
        head = EARCON_INFO + EARCON_CONFIG
        # Unique pairs identify the exact retained source range even
        # when a movie edit retrieves the same packet twice.
        pairs = [(n+1, -32768+n) for n in range(928)]
        header = f'{1:07b}{37:07b}{5:07b}{96:08b}{len(pairs):016b}'
        ramp = packet(21, align(header + bits(b''.join(pack('>hh', *v) for v in pairs))), 2049)
        tones = [packet(2, frame(g, '0')) for g in GAINS]
        units = [packet(1, ROLL_CONFIG) + packet(2, initial()),
                 packet(17, b'\xa4\0') + tones[1],
                 TRIM + head + ramp + tones[2],
                 packet(17, b'\x80\x4f') + head + EARCON_LAST + earcon_pcm(7, 44, '1234abcd') + tones[0],
                 tones[1], head + EARCON_LAST + earcon_pcm(3, 9, '0001ffff') + tones[2]]
        a = b''.join(pack('<hh', *v) for v in pairs)
        b, c = bytes.fromhex('3412cdab')*7, bytes.fromhex('0100ffff')*3
        dry = bytes(1024*4) + a + b + bytes((945-7+1024)*4) + c + bytes(1021*4)
        # A coarse media clock and a 48 kHz edit clock, with overlapping
        # and repeated source cuts, and a completely silent last interval.
        edits = [(51, 40), (19, -1), (60, 21), (51, 40), (80, 60)]
        edited = b''.join(dry[t*48*4:(t*48+n)*4] if t != -1 else bytes(n*4) for n, t in edits)
        track = b''.join(units)
        self.assertEqual(self.extract_earcons(track, stream=None)[1], a+b+c)
        cases = [(None, track, 0)]
        for start in (None, 2**35+100):
            cuts = [(n, t+(start or 0) if t >= 0 else t) for n, t in edits]
            data, pos = movie(units, [21, 0, 20, 19, 22, 21], b'mhm1', b'', scale=1000, start=start,
                              sync=[True]+[False]*5, edits=cuts, movie_scale=48000, edit_version=1)
            cases.append((1, data, pos))
            info, pcm = self.extract_earcons(data, timeline='movie')
            self.assertEqual((info['frames'], pcm), (len(edited)//4, edited))
            rows = self.extract_earcons(data, timeline='movie', inspect=True)
            pieces = sorted((r['start_sample'], r['frames'], r['packet_sample_offset'], r['attenuation_code'])
                            for r in rows)
            self.assertEqual(pieces, [(0, 32, 896, 96), (32, 7, 0, 44), (86, 44, 0, 96),
                                      (130, 32, 896, 96), (162, 7, 0, 44)])
        for stream, data, pos in cases:
            info, pcm = self.extract_earcons(data, stream=stream, timeline='programme')
            self.assertEqual((info['frames'], info['earcon_frames'], info['sequences'], pcm),
                             (len(dry)//4, 938, 2, dry))
            rows = self.extract_earcons(data, stream=stream, timeline='programme', inspect=True)
            self.assertEqual([(r['access_unit'], r['start_sample'], r['main_frames'], r['sequence'],
                               r['trim_start'], r['trim_end'], r['attenuation_code']) for r in rows],
                             [(2, 1024, 928, 0, 96, 0, 96), (3, 1952, 945, 0, 0, 79, 44),
                              (5, 3921, 1024, 1, 0, 0, 9)])
            self.assertEqual([r['main_offset'] for r in rows],
                             [pos + sum(map(len, units[:i+1])) - len(tones[i%3]) for i in (2, 3, 5)])

    def test_fixed_earcon_clock(self):
        for index, count in ((3, 1024), (5, 1536), (6, 2048), (8, 3072)):
            cfg = packet(1, bytes([11, (index << 3) | 1]) + STEREO[2:])
            first = cfg + fixed_earcon(count, 16, '1234abcd') + IFRAME
            end = fixed_earcon(count, 32, '0001ffff', keep=11) + NEXT
            # Switch to a variable-size sequence after the fixed tail.
            other = EARCON_INFO + EARCON_CONFIG + EARCON_LAST + earcon_pcm(5, 48) + NEXT
            raw = first + end + other
            a = bytes.fromhex('3412cdab') * count
            b = bytes.fromhex('0100ffff') * 11
            c = bytes.fromhex('0080ff7f') * 5
            self.assertEqual(self.extract_earcons(raw, stream=None)[1], a+b+c)
            expected = a + b + bytes((count-11)*4) + c + bytes((count-5)*4)
            for start in (None, (1 << 35) + 17):
                cuts = [(23, (start or 0) + count - 5), (7, -1), (23, (start or 0) + count - 5)]
                data, _ = wrap(first, end, other, ticks=[count]*3, sync=[True, False, False],
                               start=start, edits=cuts, edit_version=1)
                info, pcm = self.extract_earcons(data, timeline='programme')
                self.assertEqual((info['earcon_frames'], info['sequences'], pcm), (count+16, 2, expected))
                cut = a[-20:] + b + bytes(7*4)
                self.assertEqual(self.extract_earcons(data, timeline='movie')[1], cut + bytes(7*4) + cut)
                rows = self.extract_earcons(data, timeline='programme', inspect=True)
                self.assertEqual([(r['start_sample'], r['frames'], r['attenuation_code']) for r in rows],
                                 [(0, count, 16), (count, 11, 32), (2*count, 5, 48)])

    def test_fixed_earcon_lengths(self):
        # The main AU loses 96 samples on the left. The cue loses 96 on
        # the right. The two surviving intervals have a common origin.
        unit = CFG + TRIM + fixed_earcon(1024, 1, '0000ffff', keep=928) + IFRAME
        self.assertEqual(self.extract_earcons(unit, stream=None, timeline='programme')[1],
                         bytes.fromhex('0000ffff') * 928)
        too_long = CFG + TRIM + fixed_earcon(1024, 1, '0000ffff', keep=929) + IFRAME
        self.extract_earcons(too_long, stream=None, timeline='programme', reject=True)
        first = CFG + fixed_earcon(1024, 1, '0000ffff') + IFRAME
        wrong = fixed_earcon(2048, 1, '0000ffff', keep=7)
        # A fitting tail cannot replace a matching nominal frame size.
        self.extract_earcons(CFG + wrong + IFRAME, stream=None, timeline='programme', reject=True)
        self.extract_earcons(first + wrong + NEXT, stream=None, reject=True)
        self.extract_earcons(first + EARCON_INFO + EARCON_CONFIG + EARCON_LAST + earcon_pcm(7),
                             stream=None, reject=True)
        for keep in (0, -1):
            self.extract_earcons(fixed_earcon(1024, 1, '0000ffff', keep=keep), stream=None, reject=True)

    def test_earcon_timing_boundaries(self):
        head = EARCON_INFO + EARCON_CONFIG
        end = head + EARCON_LAST + earcon_pcm(4)
        for units in ((CFG + TRIM + head + earcon_pcm(927) + IFRAME, end + NEXT),
                      (CFG + TRIM + head + EARCON_LAST + earcon_pcm(929) + IFRAME,),
                      (CFG + IFRAME + end,), (CFG + packet(17, b'\xa4\0') + end + IFRAME,)):
            wrapped, _ = wrap(*units, sync=[True]+[False]*(len(units)-1))
            for data, stream in ((b''.join(units), None), (wrapped, 1)):
                self.extract_earcons(data, stream=stream, timeline='programme', reject=True)
        # A short final packet is legal even if its main frame is longer.
        # The next moof repeats the config without resetting the programme clock.
        first, _ = wrap(CFG + TRIM + head + earcon_pcm(928) + IFRAME, start=17, ticks=[928])
        movie_data, pos = append_fragment(first, CFG + end + IFRAME)
        _, last = self.extract_earcons(movie_data, timeline='programme', inspect=True)
        self.assertEqual((last['start_sample'], last['main_offset']), (928, pos+len(CFG+end)))
        self.extract_earcons(wrap(CFG + IFRAME + end, CFG + IFRAME)[0], timeline='programme', reject=True)
        # Compact mode keeps its packet-level semantics. A movie may
        # replay only a silent interval or disagree with the coded clock.
        unit = CFG + end + IFRAME
        info, data = self.extract_earcons(wrap(unit, edits=[(29, 5)])[0], timeline='movie')
        self.assertEqual((info['earcon_frames'], data), (0, bytes(29*4)))
        drift = wrap(unit, ticks=[1023])[0]
        self.extract_earcons(drift, timeline='movie', reject=True)
        self.assertEqual(self.extract_earcons(drift, timeline='programme')[0]['frames'], 1024)
        for cfg in (bytes([11, 0x21]) + STEREO[2:], bytes([15]) + STEREO[1:]):
            data = packet(1, cfg) + end + IFRAME
            self.assertEqual(self.extract_earcons(data, stream=None)[0]['frames'], 4)
            self.extract_earcons(data, stream=None, timeline='programme', reject=True)
        for index, count in ((5, 1536), (6, 2048), (8, 3072)):
            cfg = packet(1, bytes([11, (index << 3) | 1]) + STEREO[2:])
            sample = cfg + head + earcon_pcm(count) + IFRAME
            data, _ = wrap(sample, end + NEXT, sync=[True, False], ticks=[count]*2, edits=[(count*2, 0)])
            _, pcm = self.extract_earcons(data, timeline='movie')
            self.assertEqual(pcm, bytes.fromhex('0080ff7f')*(count+4)+bytes(4*(count-4)))

    def test_earcon_sequence_and_packet_offsets(self):
        head = EARCON_INFO + EARCON_CONFIG
        # An escaped application label and a reused earcon label accompany
        # opaque payloads resembling a second frame and an end marker.
        first = CFG + packet(128, IFRAME, 2**32+3) + TRIM + IFRAME + head + earcon_pcm(928)
        second = CFG + IFRAME + packet(517, EARCON_LAST, 2049) + head + EARCON_LAST + earcon_pcm(4, 44, '1234abcd')
        raw = self.inspect(first + second, stream=None, fmt='mpegh-earcon')
        self.assertEqual([(r['frames'], r['last'], r['attenuation_code']) for r in raw],
                         [(928, False, 96), (4, True, 44)])
        plain, pos = wrap(first, second, ticks=[928, 1024])
        # Repeated in-band configuration in a new moof preserves the
        # earcon sequence, even though the next mdat is non-contiguous.
        part, begin = wrap(first, ticks=[928], start=2**34)
        split, end = append_fragment(part, second)
        for data, offsets in ((plain, [pos, pos + len(first)]), (split, [begin, end])):
            rows = self.inspect(data, fmt='mpegh-earcon')
            self.assertEqual(len(rows), 2)
            for row, ref, at, sample in zip(rows, raw, offsets, (first, second)):
                start = at + sample.index(head)
                expected = dict(ref, info_offset=start, config_offset=start + len(EARCON_INFO),
                                data_offset=start + len(head) + (len(EARCON_LAST) if ref['last'] else 0))
                self.assertEqual(row, expected)
            info, pcm = self.extract_earcons(data)
            self.assertEqual(info, dict(format='s16le', sample_rate=48000, channels=2, frames=932, sequences=1))
            self.assertEqual(pcm, bytes.fromhex('0080ff7f') * 928 + bytes.fromhex('3412cdab') * 4)
            detail = self.inspect(data)
            self.assertEqual([(r['type'], r['label']) for r in detail if r['type'] >= 128],
                             [(128, 2**32+3), (517, 2049)])
            self.assertEqual([r['clock_delta_ticks'] for r in detail if r['type'] == 2], [0, 0])
            self.assertEqual([r['truncation']['samples'] for r in detail if 'truncation' in r], [96, 96, 0])
            for fmt in ('mhas', 'mpegh'):
                packets = detail if fmt == 'mpegh' else self.inspect(data, fmt=fmt)
                self.assertEqual([r['packet_file_offset'] for r in packets if r['type'] == 21],
                                 [r['data_offset'] for r in rows])

        # A new moof may repeat the programme configuration while the
        # earcon loudness must stay fixed until its own end marker.
        changed = second.replace(EARCON_CONFIG, packet(20, bytes.fromhex('0218c94296c0'), 2049))
        invalid, pos = append_fragment(part, changed)
        error = self.inspect(invalid, fmt='mpegh-earcon', reject=True)
        self.assertIn(f'byte {pos + second.index(EARCON_CONFIG)}:', error)
        self.extract_earcons(invalid, reject=True)

    def test_earcon_track_selection(self):
        from dts_mp4_fixture import Track, mp4

        # Reuse interleaved audio chunks with plain AudioSampleEntry headers.
        head = EARCON_INFO + EARCON_CONFIG + EARCON_LAST
        sample = CFG + head + earcon_pcm(2) + IFRAME + head + earcon_pcm(1, 32, '0001ffff')
        other = CFG + IFRAME + head + earcon_pcm(4)
        tracks = [Track((au, CFG + IFRAME), 1024, 48000, None, waveforms=0) for au in (sample, other)]
        for fragmented in (False, True):
            data, positions = mp4(*tracks, fragmented=fragmented, sync=False, separate_mdats=True)
            data = data.replace(words(36) + b'sowt', words(36) + b'mhm1')
            for i, groups in enumerate(([2, 1], [4])):
                rows = self.inspect(data, fmt='mpegh-earcon', stream=i)
                self.assertEqual([r['frames'] for r in rows], groups)
                self.assertEqual(rows[0]['info_offset'], positions[i][0] + tracks[i].samples[0].index(head))
                info, pcm = self.extract_earcons(data, stream=i)
                self.assertEqual((info['sequences'], info['frames']), (len(groups), sum(groups)))
                self.assertEqual(pcm, bytes.fromhex('0080ff7f') * groups[0] + (b'' if i else bytes.fromhex('0100ffff')))

    def test_earcon_sample_boundary_and_rejection(self):
        head = EARCON_INFO + EARCON_CONFIG
        pcm = earcon_pcm(4)
        last = head + EARCON_LAST + pcm
        # These packets form a valid raw frame. An mhm1 sample cannot
        # supply the missing PCM of a group begun in the previous sample.
        split = CFG + IFRAME + head + EARCON_LAST
        self.assertEqual(len(self.inspect(split + pcm + NEXT, fmt='mpegh-earcon', stream=None)), 1)
        for start in (None, 300):
            data, pos = wrap(split, pcm + NEXT, start=start, sync=[True, False])
            err = self.inspect(data, fmt='mpegh-earcon', reject=True)
            self.assertIn(f'byte {pos + len(split)}:', err)
            self.extract_earcons(data, reject=True)
        valid = CFG + last + IFRAME
        broken = dict(no_marker=CFG + IFRAME + head + pcm,
                      no_data=split, interrupted=CFG + head + IFRAME + EARCON_LAST + pcm,
                      no_main=CFG + last, late_trim=CFG + IFRAME + last + TRIM,
                      invalid_marker=CFG + IFRAME + head + packet(17, b'\x80\x01', 2049) + pcm,
                      short_payload=CFG + IFRAME + head + EARCON_LAST + packet(21, b'\x02', 2049),
                      unknown_type=CFG + IFRAME + packet(22, b'\0', 2049),
                      unknown_label=CFG + IFRAME + packet(19, bytes.fromhex('034ab0010ab008'), 2050))
        for name, sample in broken.items():
            with self.subTest(case=name):
                data, _ = wrap(valid, sample)
                self.inspect(data, reject=True)
                self.extract_earcons(data, reject=True)
        # Across a sample boundary two groups still need a main frame between them.
        self.extract_earcons(wrap(CFG + IFRAME + last, valid)[0], reject=True)
        plain, _ = wrap(CFG + IFRAME)
        self.assertEqual(self.inspect(plain, fmt='mpegh-earcon'), [])
        self.extract_earcons(plain, reject=True)
        self.extract_earcons(wrap(valid)[0], stream=0, reject=True)
        bare, _ = wrap(ROLL_AU, codec=b'mha1', boxes=ROLL_MHAC)
        self.inspect(bare, fmt='mpegh-earcon', reject=True)
        self.extract_earcons(bare, reject=True)

    def check_preroll(self, data, position, roll):
        raw = ''.join(f'{v:08b}' for v in data)

        def extract(offset, size):
            start = 8 * position + offset
            return int(raw[start:start + 8 * size], 2).to_bytes(size, 'big')

        self.assertEqual(extract(roll['config_bit_offset'], roll['config_bytes']), ROLL_CONFIG)
        inner, = roll['frames']
        self.assertEqual(extract(inner['bit_offset'], inner['bytes']), b'\x80\x01')

    def test_preroll_source_bits(self):
        cfg = packet(1, ROLL_CONFIG)
        for start in (None, 1000):
            data, _ = wrap(cfg + packet(2, ROLL_AU), start=start)
            _, frame = self.inspect(data)
            self.check_preroll(data, frame['packet_file_offset'] + frame['header_bytes'], frame['preroll'])
            self.inspect(wrap(cfg + packet(2, ROLL_AU[:-1]), start=start)[0], reject=True)

    def test_mha1_out_of_band(self):
        config, pre, _ = self.inspect(packet(1, ROLL_CONFIG) + packet(2, ROLL_AU) + IFRAME, stream=None)
        for start in (None, (1 << 34) + 128):
            data, pos = wrap(ROLL_AU, b'\x80', codec=b'mha1', boxes=ROLL_MHAC, sync=[True, False], start=start)
            first, second = self.inspect(data)
            for i, row in enumerate((first, second)):
                self.assertEqual(row['sample_entry'], 'mha1')
                self.assertEqual((row['mhac_profile_level'], row['mhac_reference_layout']), (11, 2))
                self.assertEqual(row['config_file_offset'], data.index(ROLL_MHAC) + 13)
                self.assertEqual((row['offset'], row['mp4_offset']), (i * len(ROLL_AU), pos + i * len(ROLL_AU)))
                self.assertEqual(row['bytes'], 1 if i else len(ROLL_AU))
                self.assertEqual(row['mp4_bytes'], row['bytes'])
                self.assertEqual(row['decode_time'], (start or 0) + i * 1024)
                self.assertEqual((row['duration'], row['timescale']), (1024, 48000))
                self.assertTrue(row['independent'])
                self.assertEqual((row['timing']['samples'], row['clock_delta_ticks']), (1024, 0))
                self.assertEqual(row['mp4_sync'], i == 0)
                self.assertFalse(set(row) & {'type', 'label', 'header_bytes', 'packet_file_offset'})
            self.assertEqual(first['config'], config['config'])
            self.assertEqual(first['preroll'], pre['preroll'])
            self.check_preroll(data, first['mp4_offset'], first['preroll'])
            self.assertNotIn('config', second)
            self.assertNotIn('preroll', second)
            self.inspect(data, fmt='mhas', reject=True)

    def test_splice_keeps_the_two_retained_intervals(self):
        # One 1024-sample interval shared by a tail and the following head.
        left = CFG + packet(17, bytes.fromhex('8130')) + IFRAME
        right = CFG + packet(17, bytes.fromhex('a2d0')) + IFRAME
        for start in (None, 1 << 54):
            rows = self.inspect(wrap(left, right, NEXT, ticks=[720, 304, 1024],
                                     sync=[True, True, False], start=start)[0])
            frames = [r for r in rows if r['type'] == 2]
            self.assertEqual([(f['timing']['first_sample'], f['timing']['samples']) for f in frames],
                             [(0, 720), (720, 304), (0, 1024)])
            self.assertEqual([f['clock_delta_ticks'] for f in frames], [0, 0, 0])
            self.assertEqual(frames[-1]['decode_time'], (start or 0) + 1024)
            drift = self.inspect(wrap(left, right, start=start)[0])
            self.assertEqual(drift[-1]['clock_delta_ticks'], 1024)
        self.inspect(wrap(CFG + packet(17, bytes.fromhex('8401')) + IFRAME)[0], reject=True)
        row = self.inspect(wrap(CFG + packet(17, bytes.fromhex('0401')) + IFRAME)[0])[-1]
        self.assertEqual(row['timing']['samples'], 1024)

    def test_rate_conversion_and_fractional_media_clock(self):
        for profile, index, count in [(11, 3, 1024), (11, 5, 1536), (11, 6, 2048), (11, 8, 3072),
                                      (0x10, 3, 1024), (0x13, 5, 1536)]:
            config = packet(1, bytes([profile, (index << 3) | 1]) + STEREO[2:])
            row = self.inspect(wrap(config + IFRAME, ticks=[count])[0])[-1]
            self.assertEqual(row['timing'], dict(sample_rate=48000, frame_samples=count, first_sample=0, samples=count))
            self.assertEqual(row['clock_delta_ticks'], 0)
        # LC level 5 at 48 kHz admits two rates. A container timescale
        # alone cannot establish which one the receiver will use.
        ambiguous = packet(1, bytes([15]) + STEREO[1:]) + IFRAME
        row = self.inspect(wrap(ambiguous)[0])[-1]
        self.assertNotIn('timing', row)
        self.assertNotIn('clock_delta_ticks', row)
        cfg = packet(1, bytes([11, 0x21]) + STEREO[2:])
        # At 44.1 kHz the nearest end ticks are 23, 46, 70 and 93.
        for start in (None, (1 << 54) + 127):
            data, _ = movie([cfg + IFRAME, NEXT, NEXT, NEXT], [23, 23, 24, 23], b'mhm1', b'',
                            scale=1000, start=start, sync=[True, False, False, False])
            rows = self.inspect(data)
            self.assertEqual([r['clock_delta_ticks'] for r in rows[1:]], [0] * 4)

    def test_mha1_entry_and_frame_boundaries(self):
        empty = box(b'mhaC', b'\x01\x0b\x02\0\0')
        wrong_profile = box(b'mhaC', bytes([1, 12, 2, 0, len(ROLL_CONFIG)]) + ROLL_CONFIG)
        for boxes in (b'', empty, wrong_profile, ROLL_MHAC * 2, ROLL_MHAC + box(b'maeI', b''),
                      ROLL_MHAC + box(b'maeM', b''), box(b'mhaC', b'\x01\x0b\x02\0\x01\x0b')):
            with self.subTest(boxes=boxes):
                self.inspect(wrap(ROLL_AU, codec=b'mha1', boxes=boxes)[0], reject=True)
        self.inspect(wrap(ROLL_AU, codec=b'mha1', boxes=ROLL_MHAC, channels=2)[0], reject=True)
        for start in (None, 0):
            for frame in (b'', b'\x80', ROLL_AU[:-1], CFG + IFRAME):
                data, _ = wrap(frame, ROLL_AU, codec=b'mha1', boxes=ROLL_MHAC, start=start)
                self.inspect(data, reject=True)
            data, _ = wrap(b'\x80', codec=b'mha1', boxes=ROLL_MHAC, sync=[False], start=start)
            self.inspect(data, reject=True)

    def test_mha1_fragment_access(self):
        first, _ = wrap(ROLL_AU, codec=b'mha1', boxes=ROLL_MHAC, start=2400)
        data, pos = append_fragment(first, ROLL_AU)
        _, second = self.inspect(data)
        self.assertEqual((second['mp4_offset'], second['decode_time']), (pos, 3424))
        self.check_preroll(data, pos, second['preroll'])
        self.inspect(append_fragment(first, b'\x80', sync=False)[0], reject=True)
        self.inspect(append_fragment(first, b'\x80', sync=True)[0], reject=True)

    def test_fragment_reconfiguration(self):
        data, _ = wrap(FIRST, ticks=[928], start=20)
        next_sample = packet(1, STEREO, 2) + packet(2, b'\x80', 2)
        data, pos = append_fragment(data, next_sample)
        rows = self.inspect(data)
        cfg, frame = rows[-2:]
        self.assertEqual(cfg['packet_file_offset'], pos)
        self.assertEqual(frame['packet_file_offset'], pos + len(packet(1, STEREO, 2)))
        self.assertEqual((frame['decode_time'], frame['config_offset'], frame['label']), (948, len(FIRST), 2))
        self.assertNotIn('scene_offset', frame)

    def test_sample_boundaries(self):
        # The concatenation is valid MHAS. A partial packet must not borrow
        # the rest of its payload from the next MP4 sample.
        good = CFG + IFRAME
        self.assertEqual(len(self.inspect(good + NEXT, stream=None)), 3)
        for start in (None, 1000):
            data, pos = wrap(good[:-1], good[-1:] + NEXT, start=start, sync=[True, False])
            error = self.inspect(data, reject=True)
            self.assertIn(f'byte {pos + len(CFG)}:', error)
        for sample in [CFG, good + NEXT, good + TRIM, CFG + packet(9, b'\0\0') + IFRAME,
                       CFG + BUFFER + SCENE + IFRAME, CFG + packet(128, b'', 17) + SCENE + IFRAME,
                       CFG + packet(2, b'\x80', 2)]:
            self.inspect(wrap(sample)[0], reject=True)

    def test_sync_semantics(self):
        # An independent frame need not be a sync sample. In-band
        # configuration and the container's sync flag have distinct roles.
        good = CFG + IFRAME
        rows = self.inspect(wrap(good, IFRAME, sync=[True, False])[0])
        self.assertTrue(rows[-1]['independent'])
        self.assertFalse(rows[-1]['mp4_sync'])
        for start in (None, 0):
            for frames, sync in [([IFRAME], [True]), ([CFG + NEXT], [True]),
                                 ([good], [False]), ([good, good], [True, False])]:
                self.inspect(wrap(*frames, sync=sync, boxes=MHAC, start=start)[0], reject=True)

    def test_single_config_sync_points(self):
        cfg, frame = packet(1, ROLL_CONFIG), packet(2, ROLL_AU)
        head = cfg + frame
        for start in (None, (1 << 33) + 81):
            data, pos = wrap(head, frame, frame, start=start)
            rows = self.inspect(data)
            self.assertEqual([s['type'] for s in rows], [1, 2, 2, 2])
            for i, row in enumerate(rows[1:]):
                self.assertEqual((row['mp4_sync'], row['independent'], row['config_offset']), (True, True, 0))
                self.assertEqual(row['packet_file_offset'], pos + len(cfg) + i * len(frame))
                self.assertEqual(row['decode_time'], (start or 0) + 1024 * i)
                self.assertEqual(row['preroll'], rows[1]['preroll'])
            for invalid in ((head, frame, head), (head, head, frame), (head, NEXT), (CFG + IFRAME, IFRAME)):
                self.inspect(wrap(*invalid, start=start)[0], reject=True)
        part, _ = wrap(head, start=1)
        self.inspect(append_fragment(part, frame)[0], reject=True)

    def test_truncation_order_at_sync_points(self):
        cfg = packet(1, ROLL_CONFIG)
        au = packet(2, ROLL_AU)
        for extra in (packet(0, b'00', 0), BUFFER, packet(128, b'01', 1)):
            for prefix in (cfg, b''):
                # Control packets may precede the main-stream truncation.
                frames = (cfg + au, prefix + extra + TRIM + au)
                rows = self.inspect(wrap(*frames, ticks=[1024, 928])[0])
                self.assertEqual(rows[-1]['clock_delta_ticks'], 0)
                invalid = wrap(frames[0], prefix + TRIM + extra + au, ticks=[1024, 928])[0]
                self.inspect(invalid, reject=True)

    def test_entry_and_stream_scope(self):
        good = CFG + IFRAME
        self.inspect(wrap(good)[0], stream=0, reject=True)
        for codec in (b'mha1', b'mha2', b'mhm2'):
            self.inspect(wrap(good, codec=codec, boxes=MHAC)[0], reject=True)
        for boxes in [MHAC + MHAC, box(b'mhaC', b'\x02\x0b\x02\0\0'),
                      box(b'mhaC', b'\x01\x0b\x02\0\x01'), box(b'maeM', b'')]:
            self.inspect(wrap(good, boxes=boxes)[0], reject=True)
        aux = packet(1, STEREO, 17) + packet(2, b'\x80', 17)
        self.inspect(wrap(aux)[0], reject=True)


class MetadataPayloads(MovieTest):
    format_name = 'mpegh'
    fd = False

    def metadata(self, data, *options, code=0, fmt='mpegh', value='hex', error_at=None):
        with tempfile.TemporaryDirectory() as tmp:
            source = Path(tmp) / 'stream'
            source.write_bytes(data)
            args = [*streams_command(self.tool), 'inspect', fmt, source, *options, '--metadata', value]
            result = subprocess.run(args, capture_output=True)
        self.assertEqual(result.returncode, code, result.stderr)
        if error_at is not None:
            self.assertEqual(result.stderr.partition(b':')[0], f'byte {error_at}'.encode(), result.stderr)
        rows = list(map(json.loads, result.stdout.splitlines()))
        return [r for r in rows if r.get('type', 2) == 2]

    def check_segments(self, data, options, kind, parts, offsets=None):
        rows = self.metadata(data, *options)
        self.assertEqual([r['metadata_au'] for r in rows], list(range(len(parts))))
        last = len(parts) - 1
        completed = dict(type=kind, index=0, first_au=0, last_au=last,
                         segments=len(parts), hex=b''.join(parts).hex())
        self.assertEqual([r['metadata_payloads'] for r in rows], [[]]*last + [[completed]])
        for i, (row, part) in enumerate(zip(rows, parts)):
            fragment, = row['metadata_fragments']
            pos = fragment['bit_offset'] if offsets is None else offsets[i]
            self.assertEqual(fragment, dict(type=kind, index=0, bytes=len(part), bit_offset=pos,
                                            start=i == 0, end=i == last))
            # Re-read each fragment from its physical location, even when
            # an MP4 edit skips it or the next AU starts a different moof.
            base = (row['mp4_offset'] if row.get('sample_entry') == 'mha1'
                    else row.get('packet_file_offset', row['offset']) + row['header_bytes'])
            begin = base * 8 + pos
            self.assertNotEqual(begin % 8, 0)
            self.assertEqual(bits(data)[begin:begin + len(part)*8], bits(part))

    def test_metadata_segments(self):
        for kind, codec, layout, whole in [(5, oam, 2, oam.metadata()[0]),
                                            (7, hoa, 6, hoa.metadata(hoa.START, *hoa.FIRST))]:
            # A complete payload inside AudioPreRoll belongs to the hidden
            # AU. Only the three outer fragments contribute to this result.
            cfg = codec.config(preroll=True, fragmented=True, default=1)
            parts = [whole[:1], whole[1:-1], whole[-1:]]
            prefix = 'roll' if codec is oam else 'prefix'
            prior = codec.au(0, whole, segment='11', **{prefix: '0'})
            frames = [codec.au(int(i != 0), part, segment=flags, use_default=i != 1,
                               **{prefix: oam.roll(prior) if not i else '0'})
                      for i, (part, flags) in enumerate(zip(parts, ('10', '00', '01')))]
            samples = [packet(2, f) for f in frames]
            samples[0] = SYNC + packet(1, cfg) + samples[0]
            mhac = box(b'mhaC', bytes([1, cfg[0], layout, 0, len(cfg)]) + cfg)
            sources = [('mhas', b''.join(samples), ())]
            for entry, access, boxes in [(b'mha1', frames, mhac), (b'mhm1', samples, b'')]:
                args = dict(codec=entry, boxes=boxes)
                normal, _ = wrap(*access, sync=[True, False, False], **args)
                head, _ = wrap(*access[:2], sync=[True, False], start=2**34, **args)
                # Each moof begins with a sync sample. The same mhm1
                # configuration can recur without losing pending bytes.
                tail = codec.au(0, parts[-1], use_default=True, segment='01', **{prefix: oam.roll(prior)})
                if entry == b'mhm1':
                    tail = packet(1, cfg) + packet(2, tail)
                partial = self.metadata(head, '--coded-stream', '1', code=1)
                self.assertEqual([r['metadata_payloads'] for r in partial], [[], []])
                split, _ = append_fragment(head, tail)
                for data in (normal, split):
                    sources.append((entry, data, ('--coded-stream', '1')))
            for entry, data, options in sources:
                with self.subTest(kind=kind, entry=entry, size=len(data)):
                    self.check_segments(data, options, kind, parts)

    def test_metadata_after_bed_and_fill(self):
        from mpegh_lengths import element, lengths, surround

        whole = oam.metadata()[0]
        cfg = oam.config(bed_cicp=6, sequence='P', fill_before=hoa.fill_element())
        # All four 5.1 bed elements are bit-counted. The escaped byte
        # count belongs to FILL, not the unfragmented OAM that follows.
        prefix = '1' + ''.join(map(element, surround(0)))
        prefix += '10' '11111111' + f'{2:016b}' + bits(b'\xa5'*255)
        prefix += '10' + f'{len(whole):08b}'
        objects = element(bed.audio_bits(2, 0, sequence='P', frequencies=(6, 7)))
        data = packet(1, lengths(cfg, objects=True)) + packet(2, align(prefix + bits(whole) + objects))
        frame, = self.metadata(data)
        self.metadata(packet(1, lengths(cfg, objects=True)) + packet(2, align('1' * 17)), code=1)
        self.assertEqual(frame['metadata_fragments'][0]['bit_offset'], len(prefix))
        self.assertEqual(frame['metadata_payloads'],
                         [dict(type=5, index=0, first_au=0, last_au=0, segments=1, hex=whole.hex())])
        # A normal header inspection also accepts an unsized leading CPE.
        # Extraction must not scan its audio for a plausible extension tag.
        data = packet(1, oam.config(True)) + packet(2, oam.au(0, whole, True))
        self.assertNotIn('metadata_payloads', self.inspect(data, stream=None)[-1])
        if self.fd:
            self.check_segments(data, (), 5, [whole], [83])
        else:
            self.assertEqual(self.metadata(data, code=1, error_at=0), [])

    def test_unsized_bed_and_hoa_fragments(self):
        # Include the independence bit and the 12-bit extension header.
        # AU 1 uses the previous arithmetic context in every audio channel.
        for kind, codec, opts, level, whole, offsets in (
                (5, oam, dict(bed=True), 0x0c, oam.metadata()[0], (85, 76)),
                (5, oam, dict(bed_cicp=6), 0x0c, oam.metadata()[0], (227, 202)),
                (5, oam, dict(bed_cicp=6), 0x11, oam.metadata()[0], (227, 202)),
                (7, hoa, dict(last=True), 0x0c, hoa.metadata(hoa.START, *hoa.FIRST), (161, 145))):
            with self.subTest(kind=kind, options=opts, level=level):
                cfg = codec.config(fragmented=True, level=level, **opts)
                cut = len(whole)//2
                parts = whole[:cut], whole[cut:]
                first = codec.au(0, parts[0], segment='10', **opts)
                second = codec.au(1, parts[1], segment='01', **opts)
                head = SYNC + packet(1, cfg) + packet(2, first)
                tail = packet(2, second)
                raw = head + tail
                plain = self.inspect(raw, stream=None)
                self.assertEqual([r['independent'] for r in plain if r['type'] == 2], [True, False])
                if not self.fd:
                    self.assertEqual(self.metadata(raw, code=1, error_at=len(SYNC)), [])
                    continue
                self.check_segments(raw, (), kind, parts, offsets)
                # Identical configuration refreshes retain both the open
                # fragment and the spectral history of the preceding bed.
                self.check_segments(head + packet(1, cfg) + tail, (), kind, parts, offsets)
                for start in (None, 2**35):
                    # The default edit hides the first sample from playback.
                    data, _ = wrap(head, tail, sync=[True, False], start=start)
                    self.check_segments(data, ('--coded-stream', '1'), kind, parts, offsets)

    def test_unsized_preroll_window_history(self):
        from fixtures import mpegh_separate

        cfg = oam.config(True, preroll=True, fragmented=True)
        mhac = box(b'mhaC', bytes([1, cfg[0], 2, 0, len(cfg)]) + cfg)
        whole = oam.metadata()[0]
        parts = whole[:5], whole[5:]

        def frame(i, part, flags, roll='0'):
            coded = bits(mpegh_separate.FRAMES[i])
            core = coded[1:mpegh_separate.BOUNDARIES[i][2]]
            objects = bed.audio_bits(2, int(coded[0] == '0'), sequence='SS', frequencies=(6, 7))
            return align(coded[0] + roll + core + oam.extension(part, segment=flags) + objects)

        prior = frame(7, whole, '11')
        roll = oam.roll(prior)
        first = frame(8, parts[0], '10', roll)
        second = frame(9, parts[1], '01')
        offsets = (240 + len(roll) + 12, 385 + 1 + 12)
        for start in (None, 2**34):
            data, _ = wrap(first, second, codec=b'mha1', boxes=mhac, sync=[True, False], start=start)
            if self.fd:
                self.check_segments(data, ('--coded-stream', '1'), 5, parts, offsets)
            else:
                self.assertEqual(len(self.inspect(data)), 2)
                rows = self.metadata(data, '--coded-stream', '1', code=1, error_at=data.index(mhac) + 13)
                self.assertEqual(rows, [])
        if not self.fd:
            return

        # The right channel must enter a short window from LONG_START.
        # Change only the embedded predecessor's right sequence to ONLY_LONG.
        pos = 1 + mpegh_separate.BOUNDARIES[7][1] + 8
        changed = align(bits(prior)[:pos] + '00' + bits(prior)[pos+2:])
        bad = frame(8, parts[0], '10', oam.roll(changed))
        data, at = wrap(bad, second, codec=b'mha1', boxes=mhac, sync=[True, False])
        self.assertEqual(self.metadata(data, '--coded-stream', '1', code=1, error_at=at), [])
        # With a real preceding frame the decoder skips the redundant pre-roll.
        warm = packet(1, cfg) + packet(2, prior) + packet(2, bad) + packet(2, second)
        rows = self.metadata(warm)
        self.assertEqual([r['metadata_au'] for r in rows], [0, 1, 2])
        self.assertEqual(rows[1]['metadata_payloads'], [])
        self.assertEqual(rows[2]['metadata_payloads'],
                         [dict(type=5, index=0, first_au=1, last_au=2, segments=2, hex=whole.hex())])

    def test_unsized_prefix_reset_and_failure(self):
        cfg = oam.config(True)
        initial, update = oam.frames(True)
        head = packet(1, cfg) + packet(2, initial)
        # Keep the real OAM bytes in place but select an unsupported
        # time-domain core in the preceding pair. Header inspection still works.
        bad = packet(2, bytes([update[0] | 0x40]) + update[1:])
        data, pos = wrap(head, bad, sync=[True, False])
        self.assertFalse(self.inspect(data)[-1]['independent'])
        if not self.fd:
            self.assertEqual(self.metadata(data, '--coded-stream', '1', code=1, error_at=pos), [])
            return
        prior = self.metadata(head)
        rows = self.metadata(data, '--coded-stream', '1', code=1, error_at=pos + len(head))
        self.assertEqual([r['metadata_payloads'] for r in rows], [prior[0]['metadata_payloads']])
        # The container and frame header are intact, but the dependent
        # pair ends before its second spectrum. Keep only the previous AU.
        truncated = head + packet(2, update[:3])
        self.assertEqual(self.metadata(truncated, code=1, error_at=len(head)), prior)

        for label, config in ((2, cfg), (1, oam.config(True, step=256))):
            with self.subTest(label=label):
                prefix = head + packet(1, config, label)
                data = prefix + packet(2, update, label)
                self.assertEqual(self.metadata(data, code=1, error_at=len(prefix)), prior)
        # The final OAM payload needs no audio that follows it.
        whole = oam.metadata()[0]
        prefix = '1' + bed.audio_bits(2, 0, sequence='P') + oam.extension(whole)
        self.check_segments(packet(1, cfg) + packet(2, align(prefix)), (), 5, [whole], [83])

    def test_unsized_prediction_and_fill(self):
        from fixtures.mpegh_prediction import COMPLEX

        # Long and short windows with time-differential stereo prediction.
        # Two-byte FILL uses its default length immediately before the OAM.
        cfg = oam.config(sequence='P', last=True, fragmented=True, fill_before=hoa.fill_element(default=2))
        whole = oam.metadata()[0]
        parts = (whole[:3], None, b'', whole[3:9], None, whole[9:])
        data = packet(1, cfg)
        expected = []
        for pair, part, flags in zip(COMPLEX, parts, ('10', '', '', '00', '', '01')):
            prefix = pair.payload() + '11' + bits(b'\x5a\xa5')
            data += packet(2, align(prefix + oam.extension(part, segment=flags)))
            expected.append([len(prefix) + 12] if part else [])
        if not self.fd:
            self.assertEqual(self.metadata(data, code=1, error_at=0), [])
            return
        rows = self.metadata(data)
        self.assertEqual([[f['bit_offset'] for f in row['metadata_fragments']] for row in rows], expected)
        complete = dict(type=5, index=0, first_au=0, last_au=5, segments=3, hex=whole.hex())
        self.assertEqual([row['metadata_payloads'] for row in rows], [[]]*5 + [[complete]])

    def test_metadata_label_groups(self):
        a, b = oam.metadata()[0], oam.metadata(1024)[0]
        config = packet(1, oam.config(fragmented=True))
        data = config + packet(2, oam.au(0, a[:5], segment='10'))
        data += packet(1, oam.config(fragmented=True, step=1024), 17)
        data += packet(2, oam.au(0, b, segment='11'), 17)
        # An identical refresh in the first stream preserves its pending
        # bytes and frame counter, independently of the other label group.
        data += config + packet(2, oam.au(0, a[5:], segment='01'))
        first, other, last = self.metadata(data)
        self.assertEqual([(r['label'], r['metadata_au']) for r in (first, other, last)], [(1, 0), (17, 0), (1, 1)])
        self.assertEqual(other['metadata_payloads'],
                         [dict(type=5, index=0, first_au=0, last_au=0, segments=1, hex=b.hex())])
        self.assertEqual(last['metadata_payloads'],
                         [dict(type=5, index=0, first_au=0, last_au=1, segments=2, hex=a.hex())])

    def test_parallel_metadata_elements(self):
        # Two pairs of objects and four HOA transports. Both OAM
        # declarations use one update per frame, with separate histories.
        header = bits(oam.config())[:26]
        groups = '00010' + '00100001'*2 + '01100011'
        objects = '11' '0101' '0001' '01' + bits(align('11001'))
        field = '11' '0111' + f'{len(hoa.descriptor()):04b}01' + bits(hoa.descriptor())
        channels = ''.join(oam.ELEMENT[k] for k in 'PPPSS')
        cfg = align(header + groups + '0111' '0' + objects*2 + field + channels + '0')
        audio = bed.audio_bits(2, 0, sequence='P')*2 + bed.audio_bits(4, 0, sequence='PSS')

        def segment(flags, data):
            return '10' + f'{len(data):08b}' + flags + bits(data)

        a, b = align(oam.intra(oam.START)), align(oam.intra(oam.END))
        h = hoa.metadata(hoa.START, *hoa.FIRST)
        # Neither an absent nor a zero-byte payload consumes segment flags.
        frames = [segment('10', a[:3]) + '0' + segment('11', h),
                  '10' '00000000' + segment('10', b[:4]) + '0',
                  segment('01', a[3:]) + segment('01', b[4:]) + '0']
        def au(fields):
            return packet(2, align('1' + fields + audio))

        head = packet(1, cfg) + au(frames[0]) + au(frames[1])
        first, middle, last = self.metadata(head + au(frames[2]))
        self.assertEqual(first['metadata_payloads'],
                         [dict(type=7, index=0, first_au=0, last_au=0, segments=1, hex=h.hex())])
        self.assertFalse(middle['metadata_payloads'])
        self.assertEqual(last['metadata_payloads'], [
            dict(type=5, index=0, first_au=0, last_au=2, segments=2, hex=a.hex()),
            dict(type=5, index=1, first_au=1, last_au=2, segments=2, hex=b.hex())])

        # The second element interrupts an open block. Neither completion
        # from this AU may appear in the JSON stream.
        broken = segment('01', a[3:]) + segment('11', b) + '0'
        self.assertEqual(self.metadata(head + au(broken), code=1), [first, middle])

    def test_metadata_failures(self):
        cfg = oam.config(fragmented=True)
        data = packet(1, cfg)
        payload = oam.metadata()[0]
        head = packet(2, oam.au(0, payload[:4], segment='10'))
        tail = oam.au(0, payload[4:], segment='01')
        invalid = [head, head + packet(1, oam.config(fragmented=True, step=256)) + packet(2, tail),
                   head + packet(1, cfg, 2) + packet(2, tail, 2),
                   packet(2, oam.au(0, payload, use_default=True, segment='11')),
                   packet(2, align('110' + '11111111' + '0'*16 + '11' + bits(payload)))]
        invalid += [packet(2, oam.au(0, payload, segment=f)) for f in ('00', '01')]
        invalid += [head + packet(2, oam.au(1, payload, segment=f)) for f in ('10', '11')]
        for suffix in invalid:
            with self.subTest(suffix=suffix.hex()):
                rows = self.metadata(data + suffix, code=1)
                self.assertFalse(any(row['metadata_payloads'] for row in rows))
        for fmt, opts, value in [('mhas', (), 'hex'), ('mpegh', (), 'pcm'), ('mpegh', ('--metadata', 'hex'), 'hex')]:
            self.metadata(CFG + IFRAME, *opts, fmt=fmt, value=value, code=2)


if __name__ == '__main__':
    MhmMovies.tool = MetadataPayloads.tool = sys.argv.pop(1)
    if '--fd' in sys.argv:
        sys.argv.remove('--fd')
        MetadataPayloads.fd = True
    unittest.main()
