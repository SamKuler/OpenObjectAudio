# SPDX-License-Identifier: Apache-2.0
"""MPEG-H scalar vectors from encoded FD spectra to ACN/N3D."""
import argparse
import sys
import unittest

from coded_mp4_fixture import box, movie
from fixtures.mpegh_bed import compare
from fixtures.mpegh_fd import N, align, bits
from fixtures.mpegh_hoa_dynamic import EMPTY, HOLD, RELEASE, ambient
from fixtures.mpegh_hoa_higher import core
from fixtures.mpegh_hoa_vectors import (NEW, REUSE, SCALAR, VectorField, handoff, huff_header,
                                        huff_word, huffman_codes, huffman_sweep, moving, separated_vectors)
from fixtures.mpegh_oam import roll
from mpegh_bed import mhas
from mpegh_fd_cli import MOVIE, TRACK
from mpegh_hoa import PROFILE, trimmed
from mpegh_mp4 import SYNC, packet
from mpegh_oam import ObjectFile


def raw(field, **options):
    return library.mpegh_reader(hoa=True, input_mode='access_unit', raw_config=field.config(**options))


class Vectors(unittest.TestCase):
    def check(self, field, block, expected):
        count = (field.order + 1)**2
        self.assertEqual((block.hoa_order, block.hoa_normalization, block.channels),
                         (field.order, 'n3d', count))
        self.assertEqual((block.sample_rate, block.frames, block.object_count, block.speakers),
                         (48000, len(expected), 0, ()))
        compare('HOA', block.pcm.tobytes(), expected, speakers=range(count))

    def test_orders_and_windows(self):
        self.assertTrue(library.capabilities()['mpegh_fd_hoa_vectors'])
        fields = [VectorField(2, -1, 2, diff=2), VectorField(1, 0, 3),
                  VectorField(3, 1, 6, length=2, time=7, cosine=True),
                  VectorField(3, 2, 12, length=1)]
        fields.extend(VectorField(2, 0, 3, length=t % 3, time=t, cosine=c)
                      for t in range(8) for c in (False, True))
        for field in fields:
            frames, expected = moving(field)
            with self.subTest(field=field), raw(field) as reader:
                blocks = list(reader.decode(frames))
                self.assertEqual(len(blocks), len(frames))
                for i, block in enumerate(blocks):
                    self.assertEqual((block.start_sample, block.independent), (N*i, not i))
                    self.check(field, block, expected[N*i:N*(i+1)])

    def test_ambient_handoff(self):
        field, frames, expected = handoff()
        with raw(field) as reader:
            blocks = list(reader.decode(frames))
            self.assertEqual(len(blocks), len(frames))
            for i, block in enumerate(blocks):
                self.check(field, block, expected[N*i:N*(i+1)])
            reader.reset(epoch=0)
            self.assertEqual(list(reader.decode(frames, preroll=2)), blocks[2:])

    def test_zeroth_component_without_fixed_slots(self):
        # A single additional component needs zero index bits. Length
        # modes 0 and 2 still carry the vector's contribution to W.
        for length in (0, 2):
            field = VectorField(1, -1, 2, length=length, diff=1)
            words = bytes((0, 255, 192, 128))
            frames = [field.frame(True, (SCALAR, ambient('', 0)), vectors=words),
                      field.frame(False, (REUSE, HOLD), vectors=words)]
            expected = field.expected([(field.column(words), 0)]*2)
            with self.subTest(length=length), raw(field) as reader:
                first, second = reader.decode(frames)
            self.check(field, first, expected[:N])
            self.check(field, second, expected[N:])

    def test_all_words_at_full_stride(self):
        # Sixteen transports by sixteen ACNs exhaust the quantizer and
        # force the metadata byte length into its escaped representation.
        field = VectorField(3, -1, 16)
        words = bytes(range(256))
        metadata = field.metadata(True, [SCALAR]*16, words)
        frame = align('1' '10' '11111111' + f'{len(metadata)-253:016b}' + bits(metadata)
                      + core(3, 0, field.sequence))
        columns = [field.column(words[i:i+16]) for i in range(0, 256, 16)]
        with raw(field) as reader:
            block, = reader.decode([frame])
        self.check(field, block, field.expected([columns]))

    def test_new_vector_and_noncontiguous_slots(self):
        # Omit ACN 3 when a new vector and an ambient slot enter together.
        # The byte sequence contains only vectors, in order of the slots
        # that carry them, with no gap for the intervening non-vector slot.
        field = VectorField(2, 0, 4, length=1, diff=1)
        a, b = bytes(range(92, 99)), bytes(range(140, 147))

        def column(words):
            return field.column(words[:2] + bytes([128]) + words[2:])

        frames = (field.frame(True, (NEW, ambient('10', 1), NEW), vectors=a+b),
                  field.frame(False, (REUSE, HOLD, REUSE), vectors=a+b))
        expected = field.expected([(column(a), 3, column(b))]*2)
        with raw(field) as reader:
            first, second = reader.decode(frames)
        self.check(field, first, expected[:N])
        self.check(field, second, expected[N:])

    def test_dependent_entry_from_empty_slot(self):
        # No NewChannelTypeOne bit in AU 1. The previous empty slot
        # implies a new vector, so ACN 3 is omitted as it enters ambience.
        field = VectorField(2, 0, 3, length=1, diff=1)
        words = bytes(range(30, 37))
        frames = [field.frame(True, (EMPTY, ambient('00', 2))),
                  field.frame(False, (SCALAR, ambient('10')), vectors=words),
                  field.frame(False, (EMPTY, HOLD))]
        vector = field.column(words[:2] + bytes([128]) + words[2:])
        expected = field.expected([(None, 1), (vector, 3), (None, 3)])
        with raw(field) as reader:
            blocks = list(reader.decode(frames))
        self.assertEqual(len(blocks), len(frames))
        for i, block in enumerate(blocks):
            self.check(field, block, expected[i*N:(i+1)*N])

    def test_embedded_and_trimmed_history(self):
        field = VectorField(2, -1, 1, time=5, cosine=True)
        a, b = bytes(range(9)), bytes(range(247, 256))
        expected = field.interpolated([(field.column(a),), (field.column(b),)])[N:]
        prior = field.frame(True, (SCALAR,), prefix='0', vectors=a)
        entry = field.frame(True, (SCALAR,), prefix=roll(prior), vectors=b)
        with raw(field, preroll=True) as reader:
            active, = reader.decode([entry])
            self.assertEqual((active.preroll_count, active.start_sample), (1, 0))
            self.check(field, active, expected)
            reader.reset()
            cold, = reader.decode([field.frame(True, (SCALAR,), prefix='0', vectors=b)])
            self.check(field, cold, field.expected([(field.column(b),)]))
        frames = field.frame(True, (SCALAR,), vectors=a), field.frame(False, (REUSE,), vectors=b)
        data = trimmed(N, 101, field.config(), frames)
        with library.mpegh_reader(hoa=True) as reader:
            hidden, active = reader.decode(data[i:i+1] for i in range(len(data)))
        self.assertEqual((hidden.frames, active.start_sample, active.trim_end), (0, 0, 101))
        self.check(field, active, expected[:-101])

    def test_header_and_payload_errors(self):
        field = VectorField(2, 0, 3)
        words = bytes(range(9))
        valid = field.frame(True, (SCALAR, EMPTY), vectors=words)
        for status, bad in (
                ('corrupt', field.frame(True, ('010001', EMPTY), vectors=words)),
                ('corrupt', field.frame(False, (EMPTY, REUSE), vectors=words)),
                ('corrupt', field.frame(False, (REUSE, SCALAR), vectors=(words*2)[:-1])),
                ('corrupt', field.frame(False, (REUSE, EMPTY), vectors=words, suffix=bytes([0]))),
                ('corrupt' if library.capabilities().get('mpegh_fd_hoa_codebook') else 'unsupported',
                 field.frame(True, ('010100100', EMPTY))),  # Reserved dictionary 4.
                ('corrupt' if library.capabilities().get('mpegh_fd_hoa_huffman') else 'unsupported',
                 field.frame(False, (huff_header(6, predict=False), EMPTY)))):
            with self.subTest(frame=bad.hex()), raw(field) as reader:
                reader.push(valid)
                with self.assertRaises(ooa.Error) as error:
                    reader.push(bad)
                self.assertEqual(error.exception.status_name, status)
                d = error.exception.diagnostic
                self.assertEqual((d['access_unit'], d['sample'], d['byte']), (1, N, len(valid)))
                reader.reset()
                active, = reader.decode([valid])
                self.check(field, active, field.expected([(field.column(words), None)]))


class Huffman(unittest.TestCase):
    def test_books_and_header_reuse(self):
        self.assertTrue(library.capabilities()['mpegh_fd_hoa_huffman'])
        for width in range(6, 16):
            field, frames, expected = huffman_sweep(codes, width)
            with self.subTest(width=width), raw(field) as reader:
                blocks = list(reader.decode(frames))
                self.assertEqual([b.start_sample for b in blocks], list(range(0, 6*N, N)))
                for i, block in enumerate(blocks):
                    compare('HOA', block.pcm.tobytes(), expected[i*N:(i+1)*N], speakers=range(16))

    def test_shortened_vectors_and_separate_histories(self):
        field, frames, expected = separated_vectors(codes)
        with raw(field) as reader:
            blocks = list(reader.decode(frames))
            compare('HOA', b''.join(b.pcm.tobytes() for b in blocks), expected, speakers=range(16))
            reader.reset(epoch=0)
            self.assertEqual(list(reader.decode(frames, preroll=1)), blocks[1:])

    def test_predictor_after_empty_slot(self):
        field = VectorField(1, -1, 1)
        direct = bytes((177, 112, 202, 55))
        residuals = (5, 7, -11, 3)
        payload = ''.join(huff_word(codes, 6, 4, v) for v in residuals)
        frames = [field.frame(True, (SCALAR,), vectors=direct), field.frame(False, (EMPTY,)),
                  field.frame(False, (huff_header(6, predict=True),), vectors=payload)]
        expected = field.expected([(field.column(direct),), (None,), (tuple(x/16 for x in residuals),)])
        with raw(field) as reader:
            blocks = list(reader.decode(frames))
        compare('HOA', b''.join(b.pcm.tobytes() for b in blocks), expected, speakers=range(4))

    def test_direct_to_differential_with_hidden_au(self):
        field = VectorField(1, -1, 1, time=5, cosine=True)
        direct = bytes((141, 46, 255, 128))
        a = field.column(direct)
        residuals = (7, -9, -18, 1)
        b = tuple(x + y/16 for x, y in zip(a, residuals))
        payload = ''.join(huff_word(codes, 6, 4, v) for v in residuals)
        frames = (field.frame(True, (SCALAR,), vectors=direct),
                  field.frame(False, (huff_header(6, predict=True),), vectors=payload))
        expected = field.interpolated([(a,), (b,)])[N:-17]
        data = trimmed(N, 17, field.config(), frames)
        with library.mpegh_reader(hoa=True) as reader:
            hidden, active = reader.decode(data[i:i+1] for i in range(len(data)))
        self.assertEqual((hidden.frames, active.start_sample, active.trim_end), (0, 0, 17))
        compare('HOA', active.pcm.tobytes(), expected, speakers=range(4))

    def test_ambient_mask_and_prediction(self):
        # AU 2 omits ACN 3, so its newly supplied difference in AU 3
        # starts at zero. All other ACNs continue from their old values.
        direct = bytes((255, 91, 21, 127, 128, 13, 246, 202))
        field, _, expected = handoff(direct)
        full = ''.join(huff_word(codes, 8, 5, q-128) for q in direct)
        skip = ''.join(huff_word(codes, 8, 4, 0) for _ in range(7))
        back = ''.join(huff_word(codes, 8, 4, q-128 if k == 3 else 0)
                       for k, q in enumerate(direct, 1))
        frames = [field.frame(True, (NEW, EMPTY), vectors=direct),
                  field.frame(False, (huff_header(8, new=False), ambient('10', 1)),
                              refresh=True, vectors=full),
                  field.frame(False, (huff_header(8, predict=True), HOLD), vectors=skip),
                  field.frame(False, (REUSE, RELEASE), vectors=back),
                  field.frame(False, (REUSE, EMPTY), vectors=skip + huff_word(codes, 8, 4, 0))]
        with raw(field) as reader:
            blocks = list(reader.decode(frames))
        compare('HOA', b''.join(b.pcm.tobytes() for b in blocks), expected, speakers=range(9))

    def test_late_truncation_and_reset(self):
        field = VectorField(1, -1, 1)
        head = huff_header(15, predict=True)
        prefix = huff_word(codes, 15, 4, 1)*3
        tail = huff_word(codes, 15, 4, -12345)
        direct = bytes((142, 9, 114, 233))
        initial = field.frame(True, (SCALAR,), vectors=direct)
        a = field.column(direct)
        b = tuple(x + d/8192 for x, d in zip(a, (1, 1, 1, -12345)))
        expected = field.interpolated([(a,), (b,)])[N:]
        for payload in (prefix, prefix+tail[:-9]):
            with self.subTest(payload=payload), raw(field) as reader:
                reader.push(initial)
                with self.assertRaises(ooa.Error) as failed:
                    reader.push(field.frame(False, (head,), vectors=payload))
                self.assertEqual(failed.exception.status_name, 'corrupt')
                d = failed.exception.diagnostic
                self.assertEqual((d['access_unit'], d['sample'], d['byte']), (1, N, len(initial)))
                reader.reset()
                _, block = reader.decode([initial, field.frame(False, (head,), vectors=prefix+tail)])
                compare('HOA', block.pcm.tobytes(), expected, speakers=range(4))


class VectorFiles(ObjectFile):
    def test_vector_history_through_edits(self):
        field = VectorField(2, -1, 2, diff=2)
        for codec in (b'mha1', b'mhm1'):
            bare = codec == b'mha1'
            frames, expected = moving(field, preroll=bare)
            cfg = field.config(preroll=bare)
            # Enter a reused header, cross a vector transition and repeat the cut.
            repeat = expected[N+12:N+101]
            edited = repeat + [(0.,)*9]*5 + expected[2*N-32:2*N+41] + repeat
            if bare:
                data = frames
                boxes = box(b'mhaC', bytes([1, cfg[0], 2, 0, len(cfg)]) + cfg)
            else:
                data = [packet(2, frame) for frame in frames]
                data[0] = SYNC + packet(1, cfg) + data[0]
                boxes = b''
            for origin in (None, 2**45 + 11):
                with self.subTest(codec=codec, origin=origin):
                    t = (origin or 0) + 1920
                    cut = (89, t+21)
                    track, _ = movie(data, [1920]*4, codec, boxes, scale=90000, movie_scale=48000,
                                     sync=[True, False, False, False], start=origin, edit_version=1,
                                     edits=[cut, (5, -1), (73, t+1920-60), cut])
                    for mode, rows in ((TRACK, expected), (MOVIE, edited)):
                        report, pcm = self.decode(track, *mode, profile=PROFILE)
                        self.assertEqual((report['channels'], report['frames'], report['embedded_preroll_units']),
                                         (9, len(rows), int(bare)))
                        compare('HOA', pcm, rows, speakers=range(9))

    def test_raw_stream(self):
        field, frames, expected = handoff()
        report, pcm = self.decode(mhas(field.config(), *frames), profile=PROFILE)
        self.assertEqual((report['channels'], report['dependent_access_units'], report['frames']), (9, 4, 5*N))
        compare('HOA', pcm, expected, speakers=range(9))
        unsupported = field.frame(False, ('010100', EMPTY))
        self.decode(mhas(field.config(), *frames, unsupported), profile=PROFILE, reject=True)

    def test_huffman_export(self):
        if not codes:
            self.skipTest('requires local Huffman books')
        field, frames, expected = huffman_sweep(codes, 12)
        report, pcm = self.decode(mhas(field.config(), *frames), profile=PROFILE)
        self.assertEqual((report['channels'], report['frames']), (16, 6*N))
        compare('HOA', pcm, expected, speakers=range(16))


if __name__ == '__main__':
    from python_wrapper_tests import preload_sanitizer
    parser = argparse.ArgumentParser()
    parser.add_argument('library')
    parser.add_argument('python')
    parser.add_argument('tool', nargs='*', help='ooa_streams or ooa streams')
    parser.add_argument('--huffman')
    args = parser.parse_args()
    preload_sanitizer(args.library)
    sys.path.insert(0, args.python)
    import ooa
    library = ooa.Library(args.library)
    codes = huffman_codes(args.huffman) if args.huffman else None
    suites = ['Vectors']
    if codes:
        suites.append('Huffman')
    if args.tool:
        ObjectFile.tool = args.tool
        suites.append('VectorFiles')
    unittest.main(argv=sys.argv[:1], defaultTest=suites)
