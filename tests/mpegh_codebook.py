# SPDX-License-Identifier: Apache-2.0
"""MPEG-H HOA dictionary vectors, from coded spectra to ACN samples."""
import argparse
from math import floor, isfinite
import sys
import unittest

from coded_mp4_fixture import box
from fixtures.mpegh_bed import compare
from fixtures.mpegh_fd import N
from fixtures.mpegh_hoa_codebook import Dictionaries, VqField
from fixtures.mpegh_hoa_dynamic import EMPTY, HOLD, ambient
from fixtures.mpegh_hoa_vectors import REUSE, SCALAR, huff_header, huff_word, huffman_codes
from fixtures.mpegh_oam import roll
from mpegh_directions import read_nodes
from mpegh_hoa import check_repeated_edits, trimmed
from mpegh_mp4 import SYNC, packet
from mpegh_oam import ObjectFile


def raw(field):
    return library.mpegh_reader(hoa=True, input_mode='access_unit', raw_config=field.config())


def check_pcm(field, blocks, expected):
    compare('HOA', b''.join(b.pcm.tobytes() for b in blocks), expected, speakers=range((field.order+1)**2))


class Availability(unittest.TestCase):
    def test_table_and_grid(self):
        self.assertEqual(library.capabilities().get('mpegh_fd_hoa_codebook', False), bool(books))
        field = VqField(1, -1, 1, count_bits=0)
        # A single atom when NumVVecVqElementsBits=0 occupies no count bits.
        for book, index in ((1, -34), (0, 900)):
            frame = field.frame(True, [field.header(book)], vectors=field.payload(book, [index]))
            with self.subTest(book=book), raw(field) as reader:
                if books and (book or books.nodes):
                    block, = reader.decode([frame])
                    self.assertEqual((block.hoa_order, block.channels, block.hoa_normalization), (1, 4, 'n3d'))
                    check_pcm(field, [block], field.expected([(books.vector(field, book, [index]),)]))
                else:
                    with self.assertRaises(ooa.Error) as failed:
                        reader.push(frame)
                    self.assertEqual(failed.exception.status_name, 'unsupported')
                    reader.reset(epoch=9)
                    words = bytes([0, 224, 128, 17])
                    block, = reader.decode([field.frame(True, [SCALAR], vectors=words)])
                    self.assertEqual((block.epoch, block.start_sample), (9, 0))
                    check_pcm(field, [block], field.expected([(field.column(words),)]))


class Codebook(unittest.TestCase):
    def test_orders_and_last_entry(self):
        for order in (1, 2, 3):
            field = VqField(order, -1, 1, count_bits=order)
            indices = [(1, 34), (2, 34), (3, 64), (7, (order+1)**2)]
            if books.nodes:
                indices.append((0, 900))
            for book, last in indices:
                with self.subTest(book=book, order=order), raw(field) as reader:
                    frames = [field.frame(True, [field.header(book)], vectors=field.payload(book, [1])),
                              field.frame(False, [REUSE], vectors=field.payload(book, [-last]))]
                    blocks = list(reader.decode(frames))
                    targets = [(books.vector(field, book, [entry]),) for entry in (1, -last)]
                    check_pcm(field, blocks, field.interpolated(targets))

    def test_weighted_slots_and_reuse(self):
        # The first column is normalized, the last uses absolute weights.
        # Empty slots consume gain words but no vector data.
        field = VqField(3, 1, 7, length=2, count_bits=4, time=5, cosine=True)
        slots = (field.header(1, 3), EMPTY, field.header(2, 10))
        frames, targets = [], []
        for i, weight in enumerate((1, 255, 47)):
            a = (1+i, -14, 34)
            b = (-34, 1, -9, 12, 17, -30, 20, 14, 33, -2-i)
            words = field.payload(1, a, weight) + field.payload(2, b, 255-weight)
            frames.append(field.frame(i == 0, slots, vectors=words))
            targets.append((books.vector(field, 1, a, weight), None, books.vector(field, 2, b, 255-weight)))
            slots = (REUSE, EMPTY, REUSE)
        with raw(field) as reader:
            blocks = list(reader.decode(frames))
            check_pcm(field, blocks, field.interpolated(targets))
            reader.reset(epoch=0)
            self.assertEqual(list(reader.decode(frames, preroll=1)), blocks[1:])

    def test_count_width_and_late_atoms(self):
        # Signed weights continue alternating columns 6 and 7 beyond eight atoms.
        field = VqField(3, -1, 1, count_bits=7)
        entries = tuple((-1 if i % 3 else 1)*(1+i%64) for i in range(128))
        data = field.payload(3, entries, 239)
        head = field.header(3, len(entries))
        good = field.frame(True, [head], vectors=data)
        with raw(field) as reader:
            reader.push(good)
            with self.assertRaises(ooa.Error) as failed:
                reader.push(field.frame(False, [REUSE], vectors=data[:-8]))
            self.assertEqual(failed.exception.status_name, 'corrupt')
            d = failed.exception.diagnostic
            self.assertEqual((d['access_unit'], d['sample'], d['byte']), (1, N, len(good)))
            reader.reset()
            block, = reader.decode([good])
        check_pcm(field, [block], field.expected([(books.vector(field, 3, entries, 239),)]))

    def test_new_vector_overlapping_ambience(self):
        field = VqField(2, 0, 3, length=1, diff=1)
        entries = (2, -4)
        words = field.payload(7, entries, 35)
        frames = [field.frame(True, (field.header(7, 2, new=True), ambient('10', 1)), vectors=words),
                  field.frame(False, (REUSE, HOLD), vectors=words)]
        column = books.vector(field, 7, entries, 35)
        column[3] = 0.  # New vector and additional ACN 3 enter simultaneously.
        with raw(field) as reader:
            check_pcm(field, reader.decode(frames), field.expected([(column, 3)]*2))

    def test_invalid_books_indices_and_null_norm(self):
        field = VqField(2, -1, 1)
        cases = [(k, (1,)) for k in (4, 5, 6)]
        # Equal and opposite copies sum to a null vector before normalization.
        cases += [(1, (1, 35)), (2, (-35,)), (7, (10,)), (3, (2, -2))]
        if books.nodes:
            cases.append((0, (901,)))
        for book, entries in cases:
            frame = field.frame(True, [field.header(book, len(entries))], vectors=field.payload(book, entries))
            with self.subTest(book=book, entries=entries), raw(field) as reader:
                with self.assertRaises(ooa.Error) as failed:
                    reader.push(frame)
                self.assertEqual(failed.exception.status_name, 'corrupt')

    def test_hidden_vector_and_huffman_prediction(self):
        if not codes:
            self.skipTest('requires local Huffman books')
        field = VqField(2, -1, 1, time=5, cosine=True)
        entries = (2, -64)
        a = books.vector(field, 3, entries, 117)
        q = (field.order+1)/16384
        differences = (5, -1, 0, 12, 2, -8, -6, 9, 1)
        b = [q*floor(x/q+.5) + v*3/128 for x, v in zip(a, differences)]
        words = ''.join(huff_word(codes, 8, 4, v) for v in differences)
        frames = (field.frame(True, [field.header(3, 2)], vectors=field.payload(3, entries, 117)),
                  field.frame(False, [huff_header(8, predict=True)], vectors=words))
        data = trimmed(N, 31, field.config(), frames)
        with library.mpegh_reader(hoa=True) as reader:
            hidden, active = reader.decode(data[i:i+1] for i in range(len(data)))
        self.assertEqual((hidden.frames, active.start_sample, active.trim_end), (0, 0, 31))
        check_pcm(field, [active], field.interpolated([(a,), (b,)])[N:-31])


class Files(ObjectFile):
    def test_preroll_and_repeated_edits(self):
        field = VqField(3, -1, 1, count_bits=4)
        entries = [(1, -16), (-3, 5), (4, -7)]
        head = field.header(7, 2)
        words = [field.payload(7, row, 77) for row in entries]
        expected = field.interpolated([(books.vector(field, 7, row, 77),) for row in entries])
        for codec in (b'mha1', b'mhm1'):
            bare = codec == b'mha1'
            cfg = field.config(preroll=bare)
            if bare:
                prior = field.frame(True, [head], vectors=words[0], prefix='0')
                data = [field.frame(True, [head], vectors=words[1], prefix=roll(prior)),
                        field.frame(False, [REUSE], vectors=words[2], prefix='0')]
                boxes = box(b'mhaC', bytes([1, cfg[0], 2, 0, len(cfg)]) + cfg)
            else:
                data = [packet(2, field.frame(not i, [REUSE if i else head], vectors=w))
                        for i, w in enumerate(words)]
                data[0] = SYNC + packet(1, cfg) + data[0]
                boxes = b''
            check_repeated_edits(self, codec, data, boxes, expected)


class Sweep(unittest.TestCase):
    def test_all_atoms_and_weight_rows(self):
        def groups(order):
            for book, size in ((0, 900), (1, 34), (2, 34), (3, 64), (7, (order+1)**2)):
                for index in range(1, size+1):
                    yield book, (index if index % 2 else -index,), 0
                if order == 3:
                    for w in range(256):
                        entries = tuple((-1 if i % 3 == 0 else 1)*(1+(13*i+19*w) % size)
                                        for i in range(2 + w % 127))
                        yield book, entries, w

        largest = units = values = 0
        for order in (1, 2, 3):
            field = VqField(order, -1, 1, time=0, count_bits=7 if order == 3 else 0)
            # Each transport repeats one spectrum. After the first AU the
            # overlap tail is constant, independent of the changing weights.
            dry = field.dry(0, [(0, ()), (0, ())])
            with raw(field) as reader:
                for i, (book, entries, w) in enumerate(groups(order)):
                    head = field.header(book, len(entries))
                    au = field.frame(i == 0, [head], vectors=field.payload(book, entries, w))
                    consumed, block = reader.push(au)
                    self.assertEqual((consumed, block.start_sample, block.frames), (len(au), N*i, N))
                    self.assertTrue(all(map(isfinite, block.pcm)))
                    signal = dry[N:] if i else dry[:N]
                    for k, gain in enumerate(books.vector(field, book, entries, w)):
                        actual = block.pcm[k::block.channels]
                        error = max(abs(x-y*gain) for x, y in zip(actual, signal))
                        self.assertLess(error, 1e-6, (order, book, entries, w, k))
                        largest = max(largest, error)
                    units += 1
                    values += len(block.pcm)
        print(f'{units} AUs, {values} ACN samples, maximum absolute error {largest:.8g}')


if __name__ == '__main__':
    from python_wrapper_tests import preload_sanitizer
    parser = argparse.ArgumentParser()
    parser.add_argument('library')
    parser.add_argument('python')
    parser.add_argument('tool', nargs='*', help='ooa_streams or ooa streams')
    parser.add_argument('--rom')
    parser.add_argument('--nodes')
    parser.add_argument('--huffman')
    parser.add_argument('--sweep', action='store_true', help='check every dictionary index and weight row')
    args = parser.parse_args()
    if args.sweep and not (args.rom and args.nodes):
        parser.error('--sweep requires --rom and --nodes')
    preload_sanitizer(args.library)
    sys.path.insert(0, args.python)
    import ooa
    library = ooa.Library(args.library)
    nodes = read_nodes(args.nodes) if args.nodes else None
    books = Dictionaries(args.rom, nodes) if args.rom else None
    codes = huffman_codes(args.huffman) if args.huffman else None
    suites = ['Availability']
    if books:
        suites.append('Codebook')
        if args.sweep:
            suites.append('Sweep')
        if args.tool:
            ObjectFile.tool = args.tool
            suites.append('Files')
    unittest.main(argv=sys.argv[:1], defaultTest=suites)
