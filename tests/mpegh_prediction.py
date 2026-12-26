# SPDX-License-Identifier: Apache-2.0
"""Check MPEG-H joint stereo, MDST and prediction histories against direct synthesis."""
from dataclasses import replace
import math
import sys
import unittest

from fixtures.mpegh_bed import config
from fixtures.mpegh_fd import N, align, compare
from fixtures.mpegh_prediction import COMPLEX, LONG, MASK, REAL, Pair, reconstructed, reference, short_regions
from fixtures.mpegh_windows import UNITS
from mpegh_fd_cli import MOVIE, roll_extension
from mpegh_lengths import element, lengths
from mpegh_mp4 import CFG, ROLL_CONFIG, STEREO, SYNC, packet, wrap
from mpegh_oam import ObjectFile
from mpegh_windows import with_extension


def stereo(cfg=STEREO):
    return library.mpegh_reader(input_mode='access_unit', raw_config=cfg)


class Prediction(unittest.TestCase):
    def check_pcm(self, blocks, samples):
        self.assertEqual(len(samples), len(blocks)*N)
        channels = len(samples[0])
        for i, block in enumerate(blocks):
            self.assertEqual((block.frames, block.channels, block.start_sample), (N, channels, i*N))
            self.assertEqual(len(block.pcm), N*channels)
            for n, row in enumerate(samples[i*N:(i+1)*N]):
                for ch, value in enumerate(row):
                    self.assertAlmostEqual(block.pcm[n*channels+ch], value, delta=3e-8,
                                           msg=f'AU {i}, sample {n}, channel {ch}')

    def check_sequence(self, pairs):
        with stereo() as reader:
            blocks = list(reader.decode(pair.au() for pair in pairs))
        self.check_pcm(blocks, reference(pairs))
        return [b.pcm for b in blocks]

    def test_group_stride_and_frequency_equivalence(self):
        temporal = self.check_sequence(REAL)
        # The 14-band AU inherits q=1 from the last of four 2-band
        # groups. Send the same absolute values as frequency deltas.
        alternate = list(REAL)
        alternate[3] = replace(REAL[3], fields=MASK + '1 0 0 111000 11010 11010 111010 111000 1011 100 11010')
        self.assertEqual(temporal, self.check_sequence(alternate))

    def test_tns_order(self):
        # A single pole crosses a prediction boundary. Applying the same
        # filter to both channels cannot commute with this change of q.
        for pairs in (REAL, COMPLEX):
            for order in ('before', 'after'):
                with self.subTest(complex=pairs is COMPLEX, order=order):
                    self.check_sequence((replace(pairs[0], tns=order), pairs[1]))

    def test_coefficient_history_and_mdst_are_independent(self):
        # The independent AU replaces the earlier prediction coefficients
        # while retaining the overlap. Encode the next pair of complex
        # gains in both directions for each choice of MDST history.
        for previous in (0, 1):
            for time, codes in enumerate(('11010 111010 1100 100', '100 1011 11010 100')):
                with self.subTest(previous=previous, time=time):
                    pair = Pair(LONG[1], f'1 0 1 {previous} {time} ' + codes,
                                ((0, 8, 3+5j), (8, 12, 1+6j)), previous=bool(previous))
                    self.check_sequence((REAL[0], COMPLEX[0], pair))

    def test_highest_band(self):
        # Start with independent L/R and both M/S modes. The next CPE
        # omits the residual, then gains a single-SFB pair at 928..1023.
        mask = '0 1' + '0'*23 + '1 '
        self.check_sequence((
            *(Pair(source) for source in LONG[:4]),
            Pair(LONG[4], '1 1 0 0 111010 1010', ((0, 8, 5), (8, 16, 4)), reverse=True),
            Pair(LONG[5], mask + '0 0 1 100 11010', ((0, 8, 6), (928, 1024, 3))),
            Pair(LONG[6], mask + '1 1 1 1 100 1011 1011 11011',
                 ((0, 8, 7+2j), (928, 1024, 5-3j)), previous=True, reverse=True),
            Pair(LONG[7]),
        ))

    def test_extreme_delta_words(self):
        # Both ends of the scalefactor codebook. A selected band at
        # q=0 still performs the sum and difference.
        positive, negative = '111111111111101000', '1111111111111110011'
        self.check_sequence((
            Pair(LONG[0], '1 0 0 ' + positive + negative, ((0, 8, 60), (8, 12, 0))),
            Pair(LONG[1], '1 0 0 1 ' + 2*negative, ((0, 8, 0), (8, 12, -60))),
        ))

    def test_consecutive_stop_start(self):
        # Cold KBD start, one 14/2-band short group, then two long
        # transforms with compact edges. Only the second may reuse the
        # previous MDCT. Its leading edge is sine and trailing edge KBD.
        high = tuple((128*w+96, 128*w+128, 5-3j) for w in range(8))
        self.check_sequence((
            Pair(UNITS[6], '1 0 1 100 1100 1011 0 0 1010',
                 ((0, 8, 1-2j), (8, 16, 3-2j), (16, 20, 3-3j)), kbd=True),
            Pair(UNITS[7], '0 1000001 0 1 0 0 100 1100 111010 11011',
                 short_regions([1-2j]*8) + high, kbd=True),
            replace(COMPLEX[4], source=UNITS[8], kbd=False),
            Pair(UNITS[9], '1 0 1 1 1 100 1010 1010 111010 100 11010',
                 ((0, 8, 3-2j), (8, 16, -1+6j), (16, 20, 6+1j)), previous=True, kbd=True),
        ))

    def test_recursive_prediction_range(self):
        # Alternating directions feed each reconstructed residual into
        # the next downmix while both imaginary gains grow by 0.5/AU.
        pairs = [COMPLEX[0]]
        for i in range(1, 61):
            regions = ((0, 8, complex(2, 3+5*i)), (8, 12, complex(-2, 5+5*i)))
            pairs.append(Pair(LONG[-1], f'1 {i%2} 1 1 1 0 111010 0 111010',
                              regions, reverse=bool(i%2), previous=True))
        # Locate the first spectrum outside the finite binary32 range
        # independently of the decoder's acceptance point.
        limit = next(i for i, (_, _, (a, b)) in enumerate(reconstructed(pairs))
                     if max(map(abs, a+b)) > float.fromhex('0x1.fffffep127'))
        with stereo() as reader:
            for i, pair in enumerate(pairs[:limit]):
                _, block = reader.push(pair.au())
                self.assertTrue(all(map(math.isfinite, block.pcm)), f'AU {i}')
            with self.assertRaises(ooa.Error) as error:
                reader.push(pairs[limit].au())
            self.assertEqual(error.exception.status_name, 'unsupported')
            self.assertEqual(error.exception.diagnostic['access_unit'], limit)

    def test_history_after_ordinary_stereo(self):
        # The next CPE uses L/R, no selected pairs, or selective M/S.
        # All three clear the predictor and retain reconstructed spectra.
        second = Pair(LONG[1], '1 0 0 1 0 0', ((0, 8, 2), (8, 12, -2)))
        resume = Pair(LONG[9], '1 0 1 1 1 100 1100 11010 111000',
                      ((0, 8, 1-2j), (8, 12, 3+4j)), previous=True)
        for middle in ((Pair(LONG[1]),), (Pair(LONG[1], '0 00 1 0 1'),), (second, Pair(LONG[2]))):
            with self.subTest(middle=middle[-1].fields):
                self.check_sequence((COMPLEX[0], *middle, resume))

    def test_pair_local_histories(self):
        # Two CPEs carry identical spectral payloads but different seeds.
        # Reset both arithmetic contexts without resetting the predictor,
        # then switch back to complex with the imaginary history cleared.
        def lane(seed, q0, q1):
            return (
                seed,
                Pair(LONG[1], '1 1 1 1 1 100 1010 111001 1011',
                     ((0, 8, q0-1j), (8, 12, q1+2j)), reverse=True, previous=True),
                Pair(LONG[9], '1 0 0 1 0 100', ((0, 8, q0.real), (8, 12, q1.real+1))),
                Pair(LONG[9], '1 0 1 1 1 0 1100 0 1011',
                     ((0, 8, q0.real-2j), (8, 12, q1.real+1+2j)), previous=True),
            )

        front, rear = lane(REAL[0], 6, -6), lane(COMPLEX[0], 3+3j, -6+5j)
        frames = [align(a.payload() + b.payload()[1:]) for a, b in zip(front, rear)]
        with library.mpegh_reader(bed=True, input_mode='access_unit', raw_config=config(10)) as reader:
            blocks = list(reader.decode(frames))
        self.check_pcm(blocks, [a+b for a, b in zip(reference(front), reference(rear))])

    def test_complex_seek_and_trim(self):
        self.assertTrue(library.capabilities()['mpegh_fd_prediction'])
        pcm = self.check_sequence(COMPLEX)
        # Trim the whole seed, repeat the config, then consume one byte
        # at a time. The first audible AU depends on the hidden spectrum.
        audio = [packet(2, pair.au()) for pair in COMPLEX]
        data = SYNC + CFG + packet(17, b'\xa4\0') + audio[0] + CFG + b''.join(audio[1:])
        with library.mpegh_reader() as reader:
            hidden, *audible = reader.decode(data[i:i+1] for i in range(len(data)))
            self.assertEqual((hidden.frames, audible[0].start_sample), (0, 0))
            self.assertEqual([b.pcm for b in audible], pcm[1:])
            reader.reset()
            self.assertEqual(reader.push(CFG), (len(CFG), None))
            with self.assertRaises(ooa.Error) as error:
                reader.push(audio[1])
            self.assertEqual(error.exception.status_name, 'unsupported')
            reader.reset()
            resumed = list(reader.decode([CFG + b''.join(audio)], preroll=1))
            self.assertEqual(resumed[0].epoch, 2)
            self.assertEqual([b.pcm for b in resumed], pcm[1:])

    def test_complex_preroll_window_history(self):
        def ext(pair, prior='0'):
            return with_extension(pair.au(), len(pair.payload()), prior)

        # The embedded independent AU supplies overlap at cold entry.
        # During playback the true preceding window is available, even
        # when the embedded copy would start with a different slope.
        for kbd in (False, True):
            first = replace(REAL[0], kbd=not kbd)
            hidden = replace(COMPLEX[0], kbd=kbd)
            current = REAL[0]
            ipf = ext(current, roll_extension(ROLL_CONFIG, ext(hidden)))
            with self.subTest(kbd=kbd), stereo(ROLL_CONFIG) as reader:
                warm = list(reader.decode([ext(first), ext(hidden), ipf]))
                self.check_pcm(warm, reference((first, hidden, current)))
                reader.reset()
                cold = list(reader.decode([ipf]))
                self.check_pcm(cold, reference((hidden, current))[N:])
                reader.reset()
                restored = list(reader.decode([ext(first), ext(hidden), ipf], preroll=2))
                self.assertEqual(restored[0].pcm, warm[-1].pcm)

    def test_element_boundaries_and_recovery(self):
        def bounded(pair, end=None):
            payload = pair.payload()
            return align(payload[0] + element(payload[1:end]))

        # End inside the stereo flags, the real or imaginary VLC, or
        # just before the last bit of a 56-entry short-window mask.
        with stereo(lengths(STEREO)) as reader:
            for i, end in ((0, 17), (0, 19), (0, 22), (0, 28), (0, 38), (3, 78)):
                with self.subTest(au=i, end=end):
                    prior = [bounded(p) for p in COMPLEX[:i]]
                    for au in prior:
                        reader.push(au)
                    with self.assertRaises(ooa.Error) as error:
                        reader.push(bounded(COMPLEX[i], end))
                    self.assertEqual(error.exception.status_name, 'corrupt')
                    d = error.exception.diagnostic
                    self.assertEqual((d['access_unit'], d['sample'], d['byte']), (i, i*N, sum(map(len, prior))))
                    with self.assertRaises(ooa.Error) as again:
                        reader.push(bounded(COMPLEX[i]))
                    self.assertEqual(again.exception.diagnostic, d)
                    reader.reset()
            self.check_pcm(list(reader.decode(map(bounded, COMPLEX))), reference(COMPLEX))

    def test_transform_switch_forbids_previous_window(self):
        for i in (2, 4):
            with self.subTest(au=i), stereo() as reader:
                for pair in COMPLEX[:i]:
                    reader.push(pair.au())
                # cplx_pred_all, pred_dir and complex_coef precede use_prev_frame.
                fields = COMPLEX[i].fields.replace(' ', '')
                bad = replace(COMPLEX[i], fields=fields[:3] + '1' + fields[4:])
                with self.assertRaises(ooa.Error) as error:
                    reader.push(bad.au())
                self.assertEqual(error.exception.status_name, 'corrupt')


class PredictionFile(ObjectFile):
    def test_movie_cuts(self):
        if not self.tool:
            self.skipTest('requires ooa_streams')
        frames = [packet(2, pair.au()) for pair in COMPLEX]
        frames[0] = CFG + frames[0]
        edits = [(N, 3*N + 447), (2*N, 103)]
        movie, _ = wrap(*frames, sync=[True] + [False]*5, edits=edits)
        report, pcm = self.decode(movie, *MOVIE, profile='mpegh-fd')
        self.assertEqual(report['frames'], 3*N)
        samples = reference(COMPLEX)
        compare(pcm, [s for duration, start in edits for s in samples[start:start+duration]])


if __name__ == '__main__':
    from python_wrapper_tests import preload_sanitizer
    preload_sanitizer(sys.argv[1])
    sys.path.insert(0, sys.argv[2])
    import ooa
    library = ooa.Library(sys.argv[1])
    PredictionFile.tool = sys.argv[3:]
    unittest.main(argv=sys.argv[:1])
