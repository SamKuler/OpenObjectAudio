# SPDX-License-Identifier: Apache-2.0
"""AC-4 coded samples in ISO BMFF, independently authored from Annex E."""
from struct import pack
import sys
import unittest

from coded_mp4_fixture import MovieTest, box, full, movie as coded_movie, words


def bits(fields):
    s = ''.join(f'{value:0{width}b}' for value, width in fields)
    return int(s + '0' * (-len(s) % 8), 2).to_bytes((len(s) + 7) // 8, 'big')


def variable_bits(value, width=2):
    # Part 1 §4.2.2. Each continuation starts beyond all shorter words.
    base = 1 << width
    fields = [(value % base, width), (0, 1)]
    while value >= base:
        value = value // base - 1
        fields[:0] = [(value % base, width), (1, 1)]
    return fields


def mono(seq, sync=True):
    # Self-authored mono presentation from ac4_probe_tests.cpp, 30000/1001 fps.
    return pack('>HB', seq << 4 | 4, 0xd4 | sync << 5) + bytes.fromhex('000020c0400006200000b80100')


def directory(rate, fs=1):
    # Version 2, zero presentations and one implicitly sized substream.
    return bits([(2, 2), (0, 11), (fs, 1), (rate, 4), (1, 1), (0, 4), (1, 2), (0, 1)]) + b'\0\0'


def dsi_v1(rate, fs=1, *, version=2, presentations=()):
    fields = [(1, 3), (version, 7), (fs, 1), (rate, 4), (len(presentations), 9)]
    if version == 2:
        fields += [(0, 1)]  # b_program_id
    return bits(fields + [(1, 2), (0, 64)]) + b''.join(presentations)


def channel_record(identifier=None, *, mode=0, compat=7, multiply=0, fraction=0,
                   presentation=None, group=None, multiplier=0):
    # Part 2 E.10–11. One group, optional extended ID. The speaker
    # masks specify the full-band pairs in Table A.27.
    mask = {0: 2, 1: 1, 3: 7, 4: 7, 5: 15, 6: 15, 7: 0x20007, 8: 0x20007, 9: 23, 10: 23}[mode]
    fields = [(31, 5), (compat, 3), (identifier is not None, 1)]
    if identifier is not None:
        fields += [(identifier & 31, 5)]
    body = bits(fields + [(multiply, 2), (fraction, 2), (0, 15), (1, 1), (mode, 5),
                          (mask if presentation is None else presentation, 24),
                          (0, 2), (5, 3), (1, 8), (multiplier, 2), (0, 1),
                          (mask if group is None else group, 24), (0, 5)])
    if identifier is not None and identifier >= 32:
        body += bits([(0, 6), (1, 1), (identifier, 9)])
    return bytes([1, len(body)]) + body


def object_record(identifier=None, *, enabled=None, compat=1):
    # Part 2 E.10–11. One group with two dynamic objects. The optional
    # filter includes one reserved byte before the group descriptor.
    fields = [(31, 5), (compat, 3), (identifier is not None, 1)]
    if identifier is not None:
        fields += [(identifier & 31, 5)]
    fields += [(0, 21), (enabled is not None, 1)]
    if enabled is not None:
        fields += [(enabled, 1), (1, 8), (0, 8)]
    body = bits(fields + [(4, 3), (1, 8), (0, 4), (4, 4), (0, 5)])
    if identifier is not None and identifier >= 32:
        body += bits([(0, 6), (1, 1), (identifier, 9)])
    return bytes([1, len(body)]) + body


def two_clocks(identified=True):
    # 59.94 fps, two mono groups. Presentation 1 references substream 2,
    # presentation 33 carries twice the rate in substreams 3 and 4.
    toc = [(2, 2), (0, 11), (1, 1), (8, 4), (1, 1), (1, 2), (0, 3), (0, 2)]
    for i, identifier in enumerate(((0b010, 3), (0b001111010, 9))):  # variable_bits(2)
        toc += [(1, 1), (2, 2), (7, 3), (identified, 1)]
        if identified:
            toc += [identifier]
        toc += [(i, 1 if i else 2), (0, 11), (i, 3), (0, 3), (1, 1), (i, 2)]
    toc += [(0b1011, 4), (0, 3), (1, 1), (2, 2), (0, 1)]
    toc += [(0b1011, 4), (0, 3), (3, 2), (3, 2), (0, 3), (0, 1)]
    payloads = [b'\xaa', b'\xbb'] + [mono(0)[-8:]] * 3
    return bits(toc + [(2, 5)] + [(len(p), 11) for p in payloads]) + b''.join(payloads)


# Version 0 with a single mono presentation. No bitrate or language fields.
DSI = bits([(0, 10), (1, 1), (3, 4), (1, 9), (1, 1), (0, 10), (0, 21), (0, 9), (0, 2)])


def movie(frames, deltas, *, scale=240000, dsi=DSI, extra=b'', **options):
    # Channel count and sampling rate are advisory, even for a 44.1 kHz TOC.
    boxes = (box(b'dac4', dsi) if dsi is not None else b'') + extra
    return coded_movie(frames, deltas, b'ac-4', boxes, scale=scale, channels=2, **options)


class Ac4Movies(MovieTest):
    format_name = 'ac4-toc'

    def check(self, frames, deltas, *, start=None, scale=240000, fmt='ac4-toc', **options):
        data, pos = movie(frames, deltas, start=start, scale=scale, **options)
        rows = self.inspect(data, fmt=fmt)
        self.assertEqual(len(rows), len(frames))
        stream = bytearray()
        time = start or 0
        for row, frame, delta in zip(rows, frames, deltas):
            n = len(frame)
            stream += b'\xac\x40' + (pack('>H', n) if n < 65535 else b'\xff\xff' + n.to_bytes(3, 'big')) + frame
            self.assertEqual((row['mp4_offset'], row['mp4_bytes']), (pos, n))
            self.assertEqual((row['decode_time'], row['duration'], row['timescale']), (time, delta, scale))
            pos += n
            time += delta
        reference = self.inspect(stream, stream=None, fmt=fmt)
        self.assertEqual([{k: row[k] for k in ref} for row, ref in zip(rows, reference)], reference)
        self.assertEqual(len(rows), len(reference))
        return rows

    def test_coded_order(self):
        frames = [mono(0), mono(1, False), mono(2)]
        for fmt in ('ac4', 'ac4-toc'):
            for start in (None, (1 << 34) + 72):
                rows = self.check(frames, [8008] * 3, start=start, sync=[True, False, True],
                                  compact=True, fmt=fmt)
                self.assertEqual([r['sequence'] for r in rows], [0, 1, 2])
                self.assertEqual([r['mp4_sync'] for r in rows], [True, False, True])
                if fmt == 'ac4-toc':
                    s, = rows[0]['substreams']
                    self.assertEqual((s['byte_offset'], s['audio_offset'], s['audio_bytes']), (12, 14, 3))
        data, _ = movie(frames, [8008] * 3)
        self.inspect(data, stream=0, reject=True)

    def test_fragmented_audio_offsets(self):
        # v2 mono at 59.94 and 120 fps. The two audio_size bytes
        # straddle transmission frames, including a zero-byte first slice.
        for rate, scale, delta, chunks in [
            (8, 240000, 4004, ['8026337a400012c540040080a100', '8036137a400002c14000038006200000b80100']),
            (12, 48000, 400, ['8047337ac00012c540040000a1', '8057137ac00002c14000008000',
                              '8067137ac00002c1400001000620', '8077137ac00002c1400002800000b80100']),
        ]:
            frames = list(map(bytes.fromhex, chunks))
            n = len(frames)
            for start in (None, 450):
                options = dict(scale=scale, start=start, dsi=dsi_v1(rate))
                rows = self.check(frames, [delta] * n, sync=[True] + [False] * (n-1), **options)
                self.assertFalse(any('assembled' in row for row in rows[:-1]))
                unit, = rows[-1]['assembled']
                self.assertEqual((unit['substream_index'], unit['rate_fraction'], unit['byte_count']), (1, n, 8))
                slices = []
                self.assertEqual(len(unit['fragments']), n)
                for row, frame, part in zip(rows, frames, unit['fragments']):
                    self.assertEqual((part['frame_offset'], part['sequence']), (row['offset'], row['sequence']))
                    offset = part['byte_offset'] - (row['bytes'] - row['mp4_bytes'])
                    slices.append(frame[offset:offset + part['byte_count']])
                full_audio = b''.join(slices)
                self.assertEqual(full_audio, bytes.fromhex('0006200000b80100'))
                begin = unit['audio_offset']
                self.assertEqual(full_audio[begin:begin + unit['audio_bytes']], b'\x20\x00\x00')
                partial, _ = movie(frames[:-1], [delta] * (n-1), sync=[True] + [False] * (n-2), **options)
                self.inspect(partial, reject=True)

    def test_lengths(self):
        sizes = (65534, 65535, 65536)
        frames = [mono(i).ljust(n, b'\0') for i, n in enumerate(sizes)]
        rows = self.check(frames, [8008] * 3)
        self.assertEqual([r['bytes'] for r in rows], [65538, 65542, 65543])
        self.assertEqual([r['substreams'][0]['byte_offset'] for r in rows], [12, 15, 15])

    def test_fragment_defaults(self):
        # No tfdt in the second fragment. Carry on from the previous sample,
        # with non-sync tfhd defaults overridden for the first sample only.
        first, _ = movie([mono(0)], [8008], start=59000)
        header = full(b'tfhd', words(7, 8008, 16, 0x10000), 0x20038)

        def moof(delta):
            run = full(b'trun', words(2, delta, 0), 5)
            return box(b'moof', full(b'mfhd', words(2)) + box(b'traf', header + run))

        prefix = first + moof(len(moof(0)) + 8)
        data = prefix + box(b'mdat', mono(1) + mono(2, False))
        rows = self.inspect(data)
        self.assertEqual([r['decode_time'] for r in rows], [59000, 67008, 75016])
        self.assertEqual([r['mp4_offset'] for r in rows[1:]], [len(prefix) + 8, len(prefix) + 24])
        self.assertEqual([r['iframe_global'] for r in rows], [True, True, False])

    def test_clocks(self):
        for start in (None, 1234):
            frames = [mono(i) for i in range(5)]
            rows = self.check(frames, [1601, 1602, 1601, 1602, 1602], scale=48000, start=start)
            self.assertEqual([row['clock_delta_ticks'] for row in rows], [0] * 5)
            rows = self.check(frames, [1601] * 5, scale=48000, start=start)
            self.assertEqual([row['clock_delta_ticks'] for row in rows], [0, -1, -1, -2, -3])
            rows = self.check(frames, [8008] * 5, start=start, fmt='ac4')
            self.assertEqual([row['clock_delta_ticks'] for row in rows], [3, 1, 4, 2, 0])
        for rate, scale, ticks in [(0, 48000, 2002), (8, 240000, 4004), (11, 240000, 2002),
                                   (13, 44100, 2048), (13, 48000, 2048)]:
            fs = int(scale != 44100)
            rows = self.check([directory(rate, fs)], [ticks], dsi=dsi_v1(rate, fs), scale=scale)
            self.assertEqual(rows[0]['sample_rate'], 48000 if fs else 44100)

    def test_dsi_v1(self):
        # TS 103 190-2 E.6.1 permits a different presentation count in the TOC.
        cfg = dsi_v1(3, version=0)
        rows = self.check([mono(0)], [8008], dsi=cfg)
        self.assertEqual(rows[0]['presentations'], 1)
        future = b'\x09\xff\x00\x03' + bytes(258)
        cfg = dsi_v1(8, presentations=[future])
        self.check([directory(8)], [4004], dsi=cfg)
        self.inspect(movie([directory(8)], [4004], dsi=cfg[:-1])[0], reject=True)

    def test_catalogue_preserves_dsi_order(self):
        from fixtures.ac4_presentations import objects

        records = [object_record(33), b'\x09\x01\x00', object_record(1, enabled=False), object_record(6)]
        data, _ = movie([objects(i, ids=(1, 33))[4:] for i in range(2)], [2048]*2, scale=48000,
                        dsi=dsi_v1(13, presentations=records))
        first, second = self.inspect(data)
        self.assertEqual((first['dsi_version'], first['dsi_presentations']), (1, 4))
        self.assertEqual([(r['index'], r['id'], r['enabled'], r.get('toc_index'))
                          for r in first['dsi_programs']], [(0, 33, 1, 1), (2, 1, 0, None), (3, 6, 1, None)])
        self.assertNotIn('dsi_programs', second)

    def test_dsi_presentation_boundaries(self):
        # One mono substream in the two presentation syntaxes. Version 1
        # also carries an alternative name, a target and an extended ID.
        v0 = bits([(31, 5), (0, 21), (1, 24), (0, 9), (0, 2)])
        v1 = bits([(31, 5), (0, 23), (1, 1), (0, 5), (1, 24), (0, 2),
                   (5, 3), (1, 8), (0, 3), (1, 24), (0, 4), (1, 1)])
        v1 += b'\x00\x03alt' + bits([(1, 5), (0, 11)]) + b'\x02\x01'
        for version, body in enumerate((v0, v1)):
            record = bytes([version, len(body)]) + body
            self.check([directory(8)], [4004], dsi=dsi_v1(8, presentations=[record]))
            # Bytes in the next record cannot complete the preceding one.
            for n in (1, len(body) - 1):
                short = bytes([version, n]) + body[:n]
                cfg = dsi_v1(8, presentations=[short, record])
                self.inspect(movie([directory(8)], [4004], dsi=cfg)[0], reject=True)

    def test_embedded_presentation_clock(self):
        from fixtures.ac4_embedded import channel
        from ac4_hfr_movie import track

        for start in (None, 2**44 + 11):
            packets = [channel(5, i, index=11, fraction=4, identifier=33) for i in range(4)]
            for fraction in (1, 2, 4):
                record = channel_record(33, mode=5, compat=2, fraction=fraction//2)
                dsi = dsi_v1(11, version=1, presentations=[record])
                data = track(packets, 11, 4, dsi=dsi, start=start)
                with self.subTest(start=start, fraction=fraction):
                    rows = self.inspect(data, reject=fraction != 4)
                    if fraction == 4:
                        self.assertEqual(len(rows), 4)
                        self.assertEqual(rows[0]['dsi_programs'][0]['toc_index'], 0)

    def test_dsi_presentation_clocks(self):
        raw = two_clocks()
        first, second = channel_record(1), channel_record(33, multiply=1)
        for records in ([second, first], [second]):
            row, = self.check([raw], [4004], dsi=dsi_v1(8, presentations=records))
            self.assertEqual([(p['id'], p['rate_factor']) for p in row['programs']], [(1, 1), (33, 2)])
        # With no IDs there is no ordering guarantee between the two lists.
        records = [channel_record(multiply=1), channel_record()]
        self.check([two_clocks(False)], [4004], dsi=dsi_v1(8, presentations=records))
        for records in ([channel_record(33)], [second, channel_record(1, fraction=1)]):
            data, pos = movie([raw], [4004], dsi=dsi_v1(8, presentations=records))
            self.assertEqual(self.inspect(data, fmt='ac4')[0]['presentations'], 2)
            self.assertIn(f'byte {pos}:', self.inspect(data, reject=True))

    def test_dsi_invalid_clock_codes(self):
        # Tables E.12-13 and 6.2.1.4: unused codes, out-of-range factors,
        # and simultaneous multiplication and fragmentation.
        for rate, delta, multiply, fraction in [(3, 8008, 3, 0), (3, 8008, 0, 1),
                                                (8, 4004, 2, 0), (8, 4004, 0, 2), (8, 4004, 1, 1),
                                                (11, 2002, 1, 0), (11, 2002, 0, 3)]:
            record = channel_record(multiply=multiply, fraction=fraction)
            data, _ = movie([directory(rate)], [delta], dsi=dsi_v1(rate, presentations=[record]))
            self.inspect(data, fmt='ac4', reject=True)

    def test_invalid_index(self):
        for start in (None, 0):
            data, pos = movie([mono(0)], [8008], start=start)
            # An otherwise valid frame outside mdat must still be rejected.
            self.inspect(data[:pos-4] + b'free' + data[pos:], reject=True)
            for opts in [dict(offset_delta=-1), dict(offset_delta=1), dict(scale=90000),
                         dict(dsi=DSI[:-1]), dict(dsi=None), dict(extra=box(b'dac4', DSI)),
                         dict(dsi=dsi_v1(3)[:-1]), dict(external=True)]:
                with self.subTest(start=start, opts=opts):
                    self.inspect(movie([mono(0)], [8008], start=start, **opts)[0], reject=True)
            self.inspect(movie([mono(0)], [1600], start=start, scale=48000)[0], reject=True)
            self.inspect(movie([b''], [8008], start=start)[0], reject=True)
        self.inspect(movie([mono(0, False)], [8008], sync=[False], start=0)[0], reject=True)
        self.inspect(movie([mono(0)], [8008], start=(1 << 64) - 1)[0], reject=True)

    def test_sample_diagnostics(self):
        bad_audio_size = mono(1)[:8] + b'\xff\xfe' + bytes(6)
        shallow = self.inspect(movie([bad_audio_size], [8008])[0], fmt='ac4')
        self.assertEqual(shallow[0]['sequence'], 1)
        for frame in (b'\x00', mono(1, False), directory(3), bad_audio_size):
            data, pos = movie([mono(0), frame], [8008, 8008])
            error = self.inspect(data, reject=True)
            self.assertIn(f'byte {pos + len(mono(0))}:', error)


class Ac4Selection(unittest.TestCase):
    kind = 'ac4-objects'

    def run_file(self, data, *args, **options):
        from ac4_ajoc_cli import AjocFile
        return AjocFile.run_file(self, data, *args, **options)

    def decode(self, packets, records, *selector, start=None, **options):
        data, _ = movie([p[4:] for p in packets], [2048]*len(packets), scale=48000,
                        dsi=dsi_v1(13, presentations=records), start=start)
        return self.run_file(data, '--coded-stream', '1', *selector, **options)

    def test_dsi_ordinal_and_extended_id(self):
        from ac4_objects_cli import frame
        from ac4_stereo_cli import X, Y, pair
        from fixtures.ac4_presentations import objects

        # Both programs signal short ID 1. Program 33 carries the second
        # spectrum, moving from TOC slot 1 to 0 while its DSI slot is fixed.
        packets = [objects(i, ids=(1, 33), enabled=(None, True), order=order)
                   for i, order in enumerate(((0, 1), (1, 0)))]
        expected = self.run_file(b''.join(frame(2, i, audio=pair(x=X[:1], y=Y[:1])) for i in range(2)))[1]
        a, b = object_record(1), object_record(33, enabled=True)
        future = b'\x09\x01\x00'
        for start in (None, 2**34):
            for records, index in (([b, a], 0), ([b], 0), ([future, a, b], 2)):
                for selector in (('--presentation', str(index)), ('--presentation-id', '33')):
                    with self.subTest(start=start, index=index, selector=selector):
                        report, pcm = self.decode(packets, records, *selector, start=start)
                        self.assertEqual(pcm, expected)
                        self.assertEqual((report['presentation_index'], report['presentation_id']), (1, 33))

    def test_dsi_and_toc_must_agree(self):
        from fixtures.ac4_presentations import objects

        first = objects(0, ids=(1, 33))
        a, b = object_record(1), object_record(33)
        disabled = object_record(33, enabled=False)
        extension_only = object_record()[2:] + bits([(0, 6), (1, 1), (33, 9)])
        for records, selector in [
            ([a], ('--presentation-id', '33')),  # TOC only
            ([b], ('--presentation-id', '1')),   # overridden short ID
            ([b], ('--presentation', '1')),      # TOC index outside DSI
            ([object_record(7)], ('--presentation', '0')),
            ([b, b], ('--presentation-id', '33')),
            ([b, disabled], ('--presentation', '0')),
            ([disabled], ('--presentation-id', '33')),
            ([bytes([1, len(extension_only)]) + extension_only], ('--presentation-id', '33')),
            ([b'\x09\x01\x00', b], ('--presentation', '0')),
        ]:
            with self.subTest(records=records, selector=selector):
                self.decode([first], records, *selector, reject=True)
        # Re-resolve each sample. A later missing or disabled TOC entry
        # aborts the export and discards the partial PCM file.
        for last in (objects(1, ids=(1, 7)), objects(1, ids=(1, 33), enabled=(None, False))):
            self.decode([first, last], [b], '--presentation', '0', reject=True)

    def test_default_selection_respects_descriptors(self):
        from ac4_objects_cli import frame
        from fixtures.ac4_presentations import objects

        one = frame(2, 0)
        two = objects(0, ids=(1, 33))
        for start in (None, 2**35):
            for bad in (object_record(enabled=False), object_record(7), b'\x09\x00',
                        object_record(compat=0), object_record(compat=5), channel_record()):
                with self.subTest(start=start, record=bad):
                    self.decode([one], [bad], start=start, reject=True)
            for bad in (object_record(33, compat=0), object_record(33, compat=5),
                        channel_record(33)):
                for option in (('--presentation', '0'), ('--presentation-id', '33')):
                    self.decode([two], [bad], *option, start=start, reject=True)

    def test_anonymous_requires_singletons(self):
        from ac4_objects_cli import frame
        from fixtures.ac4_presentations import objects

        packet = frame(2, 0)
        record = object_record()
        expected = self.run_file(packet)[1]
        self.assertEqual(self.decode([packet], [])[1], expected)
        self.assertEqual(self.decode([packet], [record], '--presentation', '0')[1], expected)
        for records in ([], [record, record], [object_record(0)]):
            self.decode([packet], records, '--presentation', '0', reject=True)
        self.decode([objects(0, ids=(None, 7))], [record], '--presentation', '0', reject=True)

    def test_embedded_programs_and_edits(self):
        from ac4_hfr_movie import track
        from ac4_movie_cli import MOVIE
        from fixtures.ac4_embedded import channel, shared

        for start in (None, 2**45 + 7):
            # Both presentation IDs read the same audio. The DSI only
            # lists the embedded one, whose TOC slot moves on each AU.
            packets = [shared(i, order=(i%2, 1-i%2), independent=i == 0, sus_ver=0, legacy=True)
                       for i in range(3)]
            records = [channel_record(33, compat=0)]
            data, _ = movie([p[4:] for p in packets], [2048]*3, scale=48000, start=start,
                            sync=[True, False, False], dsi=dsi_v1(13, version=1, presentations=records))
            result, pcm = self.run_file(data, '--coded-stream', '1', '--presentation', '0', kind='ac4-asf')
            self.assertEqual(result['input_dialnorm_dbfs'], {'min': -22, 'max': -22})
            self.assertEqual(pcm, self.run_file(b''.join(packets), '--presentation-id', '1', kind='ac4-asf')[1])
            self.run_file(data, '--coded-stream', '1', '--presentation-id', '1', kind='ac4-asf', reject=True)

            for version in (0, 1):
                packets = [channel(5, i, index=11, fraction=4, independent=i < 4, identifier=33,
                                   outer_id=2, sus_ver=version) for i in range(12)]
                config = dsi_v1(11, version=1, presentations=[channel_record(33, mode=5, compat=2, fraction=2)])
                cut = (35, (start or 0) + 5*1590)
                data = track(packets, 11, 4, start=start, dsi=config, edits=[cut, (11, -1), cut])
                _, raw = self.run_file(b''.join(packets), kind='ac4-asf')
                report, output = self.run_file(data, *MOVIE, '--presentation-id', '33', kind='ac4-asf')
                self.assertEqual((report['presentation_id'], report['rate_fraction'], report['frames']), (33, 4, 81))
                excerpt = raw[1590*28:1625*28]
                self.assertEqual(output, excerpt + bytes(11*28) + excerpt)

    def test_grouped_channel_masks(self):
        from fixtures.ac4_grouped_channels import frame

        # E.10.3 omits bit 6. A .1 mode still carries LFE if its
        # original-channel mask also names LFE explicitly.
        for mode, full_band in ((0, 2), (1, 1), (3, 7), (4, 7), (6, 15), (8, 0x20007), (10, 23)):
            unit = frame(mode, compat=7)
            _, pcm = self.run_file(unit, kind='ac4-asf')
            for lfe in (False, True):
                mask = full_band | (64 if lfe else 0)
                record = channel_record(mode=mode, group=mask, presentation=mask)
                with self.subTest(mode=mode, lfe=lfe):
                    if lfe and mode < 4:
                        self.decode([unit], [record], kind='ac4-asf', reject=True)
                    else:
                        self.assertEqual(self.decode([unit], [record], kind='ac4-asf')[1], pcm)

    def test_grouped_speaker_identity_and_edits(self):
        from ac4_hfr_movie import track
        from ac4_movie_cli import CODED, MOVIE
        from ac4_surround_cli import SPEAKERS
        from fixtures.ac4_grouped_channels import mixed
        from fixtures.ac4_presentation_hfr import INDEX

        # Only the channels are listed in dac4. Resolve the extended ID
        # against both TOC orders, including at continuation samples.
        def descriptor(mode, fraction, **options):
            record = channel_record(33, mode=mode, compat=2, fraction=fraction//2, **options)
            return dsi_v1(INDEX, presentations=[record])

        for mode, other in ((5, 7), (7, 9), (9, 5)):
            for fraction in (1, 2, 4):
                packets = mixed(mode, fractions=(fraction, 1))
                _, pcm = self.run_file(b''.join(packets), '--presentation-id', '33', kind='ac4-asf')
                for start in (None, 2**45 + 7):
                    with self.subTest(mode=mode, fraction=fraction, start=start):
                        # 2002 media ticks per packet, five per output sample.
                        first = 2002*fraction//5 - 13
                        cut = (51, (start or 0) + first*5)
                        data = track(packets, INDEX, fraction, start=start, dsi=descriptor(mode, fraction),
                                     edits=[cut, (7, -1), cut])
                        report, direct = self.run_file(data, *CODED, '--presentation', '0', kind='ac4-asf')
                        self.assertEqual((direct, report['presentation_id'], report['speakers']),
                                         (pcm, 33, list(SPEAKERS[mode])))
                        _, edited = self.run_file(data, *MOVIE, '--presentation-id', '33', kind='ac4-asf')
                        excerpt = pcm[first*28:(first+51)*28]
                        self.assertEqual(edited, excerpt + bytes(7*28) + excerpt)
                        for bad in (descriptor(other, fraction), descriptor(mode, fraction, presentation=7),
                                    descriptor(mode, fraction, group=7), descriptor(mode, fraction, multiplier=1)):
                            wrong = track(packets, INDEX, fraction, start=start, dsi=bad)
                            self.run_file(wrong, *CODED, '--presentation', '0', kind='ac4-asf', reject=True)

    def test_part1_dsi_versions(self):
        from ac4_mono_cli import frame
        from fixtures.ac4_presentations import channels

        def record(identifier, envelope):
            # Part 1 E.4a. The DSI v1 envelope carries version 0 and
            # config 31 instead of the single-substream flag.
            fields = [(31, 5)] if envelope else [(1, 1), (0, 10)]
            fields += [(0, 3), (1, 1), (identifier, 5), (0, 17)]
            if envelope:
                fields += [(1, 24)]
            body = bits(fields + [(0, 11)])
            return bytes([0, len(body)]) + body if envelope else body

        v0 = bits([(0, 11), (13, 4), (2, 9)]) + record(0, False) + record(7, False)
        v1 = dsi_v1(13, 0, version=0, presentations=[record(7, True), record(0, True)])
        expected = [self.run_file(frame(0, sign, 44100), kind='ac4-asf')[1] for sign in (1, -1)]
        for config, index in ((v0, 1), (v1, 0)):
            data, _ = movie([channels(0)[4:]], [2048], scale=44100, dsi=config)
            for flag, value, source in (('--presentation', index, 1), ('--presentation-id', 0, 0)):
                _, pcm = self.run_file(data, '--coded-stream', '1', flag, str(value), kind='ac4-asf')
                self.assertEqual(pcm, expected[source])
        # An ordinal in DSI v1 still needs a unique TOC match, even for
        # Part 1 membership IDs that may legally occur more than once.
        data, _ = movie([channels(0, ids=(7, 7))[4:]], [2048], scale=44100, dsi=v1)
        self.run_file(data, '--coded-stream', '1', '--presentation', '0', kind='ac4-asf', reject=True)


if __name__ == '__main__':
    Ac4Movies.tool = Ac4Selection.tool = sys.argv.pop(1)
    unittest.main(defaultTest='Ac4Movies')
