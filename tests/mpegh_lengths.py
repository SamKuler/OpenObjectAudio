# SPDX-License-Identifier: Apache-2.0
"""MPEG-H elementLengthPresent with authored CPE, SCE, LFE and extension payloads."""
from itertools import product
import sys
import unittest

from fixtures import mpegh_bed as bed, mpegh_oam as oam, mpegh_spread as spread
from fixtures.mpegh_fd import N, align, bits, reference
from fixtures.mpegh_history import BOUNDARIES, HISTORY
from fixtures.mpegh_hoa import fill_element
from mpegh_fd_cli import roll_extension
from mpegh_mp4 import ROLL_CONFIG, packet


def lengths(config, *, objects=False):
    # 26-bit LC header and layout, 5-bit group count, one inherited
    # bed, optional object group and 4-bit element count.
    flag = 26 + 5 + 9 + 8 * objects + 4
    raw = bits(config)
    return align(raw[:flag] + '1' + raw[flag+1:])


def element(payload, delta=0):
    return f'{len(payload)+delta:016b}' + payload


def surround(i):
    # 5.1 in CICP 6 order. Only the final AU alignment can add padding.
    return [bed.audio_bits(6, i, sequence=k, frequencies=f)
            for k, f in zip('PSFP', ((4, 5), (6,), (1,), (8, 9)))]


class ElementLengths(unittest.TestCase):
    def check_samples(self, blocks, expected):
        self.assertEqual(len(blocks)*N, len(expected))
        for i, block in enumerate(blocks):
            self.assertEqual((block.frames, block.start_sample, block.channels), (N, N*i, len(expected[0])))
            for n, row in enumerate(expected[i*N:(i+1)*N]):
                for ch, value in enumerate(row):
                    self.assertAlmostEqual(block.pcm[n*block.channels+ch], value, delta=2e-8)

    def test_stereo_preroll(self):
        config = lengths(ROLL_CONFIG)
        pairs = [bits(bytes.fromhex(code))[1:end] for (code, _), (_, _, end) in zip(HISTORY, BOUNDARIES)]
        prior = align('10' + element(pairs[0]))
        first = align('1' + roll_extension(config, prior) + element(pairs[0]))
        rest = [align('00' + element(pair)) for pair in pairs[1:]]
        with library.mpegh_reader(input_mode='access_unit', raw_config=config) as reader:
            blocks = list(reader.decode([first, *rest]))
            self.assertEqual(blocks[0].preroll_count, 1)
            self.check_samples(blocks, reference([HISTORY[0][1]] + [s for _, s in HISTORY])[N:])
            reader.reset()
            # One extra bit inside the embedded element consumes AU alignment.
            bad = align('10' + element(pairs[0], 1))
            with self.assertRaises(ooa.Error) as error:
                reader.push(align('1' + roll_extension(config, bad) + element(pairs[0])))
            self.assertEqual(error.exception.status_name, 'corrupt')

    def test_surround_mhas(self):
        data = packet(1, lengths(bed.config(6)))
        for i in (0, 1):
            data += packet(2, align(str(1-i) + ''.join(map(element, surround(i)))))
        with library.mpegh_reader(bed=True) as reader:
            blocks = list(reader.decode(data[i:i+1] for i in range(len(data))))
        self.assertEqual(blocks[0].speakers, bed.LAYOUTS[6])
        self.check_samples(blocks, bed.reference(6))

    def test_object_metadata(self):
        # The CPE and two SCEs are sized in bits. OAM uses its own
        # default byte count on entry, then an explicit byte count.
        for extended, fills, marked in product((False, True), repeat=3):
            with self.subTest(spread=extended, fills=fills, marked=marked):
                if extended:
                    payloads = (align('1' + spread.FIRST + '01' + spread.SWAP + '0'),
                                align('1' + spread.DELTA + '01' + spread.ABSOLUTE + '0'))
                else:
                    payloads = oam.metadata()
                cfg = oam.config(True, preroll=True, default=len(payloads[0]),
                                 oam=align('10' '000011' '000') if extended else None,
                                 fill_before=fill_element(default=2) if fills else '',
                                 fill_after=fill_element() if fills else '', fragmented=marked)
                frames = []
                for i, md in enumerate(payloads):
                    front = bed.audio_bits(2, i, sequence='P')
                    header = '10' + oam.word(len(md), 8) if i else '11'
                    ext = header + ('11' if marked else '') + bits(md)
                    objects = [bed.audio_bits(2, i, sequence='S', frequencies=(k,)) for k in (6, 7)]
                    # Both fills and OAM follow the bed CPE. Preserve their
                    # declaration order in the embedded AU and in both live AUs.
                    if fills:
                        before = '0' if i else '11' + bits(b'\xa5' * 2)
                        after = '10' + oam.word(i, 8) + bits(b'\xa5' * i)
                        ext = before + ext + after
                    data = element(front) + ext + ''.join(map(element, objects))
                    roll = '0' if i else oam.roll(align('10' + data))
                    frames.append(align(str(1-i) + roll + data))
                with library.mpegh_reader(objects=True, spread=extended, input_mode='access_unit',
                                          raw_config=lengths(cfg, objects=True)) as reader:
                    blocks = list(reader.decode(frames))
                self.assertEqual(blocks[0].preroll_count, 1)
                self.check_samples(blocks, oam.reference(True, preroll=True))
                # The first ramp inherits its start point from the hidden AU.
                first = blocks[0].object_updates[0]
                last = blocks[-1].object_updates[-1]
                self.assertEqual(last.signal_index, 3)
                if extended:
                    self.assertEqual((first.first.spread[0], first.last.spread[0]), (180., 0.))
                    self.assertEqual(last.last.spread, (60., 60., 1.5))
                else:
                    self.assertEqual((first.first.azimuth, first.last.azimuth), (15., 30.))
                    self.assertEqual(last.last.azimuth, -60.)

    def test_bed_fill(self):
        # Two consecutive fills before the first channel element and
        # one at the LFE boundary. Only the four audio elements use bit counts.
        layout = bits(bed.config(6))[:40]
        sequence = [fill_element(), fill_element(default=1), oam.ELEMENT['P'], oam.ELEMENT['S'],
                    fill_element(), oam.ELEMENT['F'], oam.ELEMENT['P']]
        config = align(layout + f'{len(sequence)-1:04b}1' + ''.join(sequence) + '0')
        frames = []
        for i in (0, 1):
            front, centre, lfe, rear = map(element, surround(i))
            prefix = '0' + '11' + bits(b'\xa5')
            middle = '10' + '11111111' + f'{2:016b}' + bits(b'\xa5' * 255)
            frames.append(align(str(1-i) + prefix + front + centre + middle + lfe + rear))
        with library.mpegh_reader(bed=True, input_mode='access_unit', raw_config=config) as reader:
            self.check_samples(list(reader.decode(frames)), bed.reference(6))
            reader.reset()
            with self.assertRaises(ooa.Error) as error:
                list(reader.decode([frames[0], frames[1][:-100]]))
            self.assertEqual(error.exception.status_name, 'corrupt')
            self.assertEqual(error.exception.diagnostic['sample'], N)

    def test_bad_length(self):
        cfg = lengths(bed.config(6))
        parts = surround(0)
        # Truncated 16-bit field, declared zero, overrun, missing final
        # FAC bit, or an unconsumed zero inside a nonfinal element.
        broken = [b'\x80\0', align('1' + '0'*16 + parts[0]), align('1' + '1'*16 + parts[0])]
        for i in range(3):
            for delta in (-1, 1):
                fields = list(map(element, parts))
                fields[i] = element(parts[i], delta) + ('0' if delta == 1 else '')
                broken.append(align('1' + ''.join(fields)))
        with library.mpegh_reader(bed=True, input_mode='access_unit', raw_config=cfg) as reader:
            for index, au in enumerate(broken):
                with self.subTest(index=index):
                    with self.assertRaises(ooa.Error) as error:
                        reader.push(au)
                    self.assertEqual(error.exception.status_name, 'corrupt')
                    reader.reset()
            good = align('1' + ''.join(map(element, parts)))
            self.check_samples(list(reader.decode([good])), bed.reference(6)[:N])


if __name__ == '__main__':
    from python_wrapper_tests import preload_sanitizer
    preload_sanitizer(sys.argv[1])
    sys.path.insert(0, sys.argv[2])
    import ooa
    library = ooa.Library(sys.argv[1])
    unittest.main(argv=sys.argv[:1])
