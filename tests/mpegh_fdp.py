# SPDX-License-Identifier: Apache-2.0
"""MPEG-H frequency-domain prediction (FDP) against an integer reference and direct synthesis."""
import argparse
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

from fixtures import mpegh_bed, mpegh_oam as oam
from fixtures.mpegh_fd import N
from fixtures.mpegh_fdp import LINES, Decoder, reference, taps
from fixtures.mpegh_fdp_vectors import (LIMITS, MONO_HIGH, MONO_LOW, MONO_LOW_MIRROR, MONO_SWITCH, NARROW,
                                        OBJECTS, OBJECTS_BED, ORDER, ROUNDING, SWITCHES, TRANSITIONS, VOICED,
                                        VOICED_AU1_ALT)
from mpegh_mp4 import CFG, STEREO, SYNC, packet

TOOL = ROM = None
TRIM_WHOLE = packet(17, b'\xa4\0')  # Remove 1,024 samples from the start of the next AU.


def payloads(sequence):
    return [bytes.fromhex(code) for code, _ in sequence]


def frames(sequence):
    return [frame for _, frame in sequence]


def raw(sequence, before=None, config=STEREO):
    before = before or {}
    return SYNC + packet(1, config) + b''.join(before.get(i, b'') + packet(2, au)
                                               for i, au in enumerate(payloads(sequence)))


# Single-channel elements: (configuration, reader options). OBJECTS has three
# object signals. OBJECTS_BED places a CICP 1 bed ahead of two objects.
MONO = mpegh_bed.config(1), dict(bed=True)
SIGNALS = {'OBJECTS': (oam.config(sequence='SSS', step=N), dict(objects=True)),
           'OBJECTS_BED': (oam.config(bed_cicp=1, step=N), dict(objects=True))}


class Capability(unittest.TestCase):
    def test_reports_the_local_tables(self):
        # The query follows OOA_MPEGH_FDP, the option that passes --rom here.
        features = library.capabilities()
        self.assertIs(library.feature_support('mpegh_fd_fdp'), bool(ROM) if library.abi >= (1, 105) else None)
        self.assertIs(features['mpegh_fd_fdp'], library.abi >= (1, 105) and bool(ROM))
        self.assertTrue(features['mpegh_fd'])


class Availability(unittest.TestCase):
    def test_flagged_dependent_long_window(self):
        # The disabled decoder stops at fdp_data_present even when the
        # following spacing index is incomplete or the band limit is low.
        first, second = payloads(VOICED)[:2]
        # Common long window, max_sfb=0 on both sides, indices 200/120.
        cases = [(STEREO, {}, first, au) for au in (second, second[:4], bytes.fromhex('0802191c84c8bc20'))]
        # A mono bed and every object SCE stop at the first flagged signal.
        cases += [(*MONO, *payloads(MONO_LOW)[:2])]
        cases += [(*SIGNALS[name], *payloads(vectors)[:2]) for name, vectors in
                  (('OBJECTS', OBJECTS), ('OBJECTS_BED', OBJECTS_BED))]
        for config, options, first, au in cases:
            with self.subTest(config=config.hex(), size=len(au)), \
                    library.mpegh_reader(input_mode='access_unit', raw_config=config, **options) as reader:
                self.assertEqual(reader.push(first)[1].frames, N)
                with self.assertRaises(ooa.Error) as error:
                    reader.push(au)
                self.assertEqual(error.exception.status_name, 'unsupported')
                self.assertEqual(error.exception.diagnostic['message'], 'unsupported MPEG-H FDP')
                self.assertEqual(error.exception.diagnostic['access_unit'], 1)


class Base(unittest.TestCase):
    largest = 0.
    samples = 0

    @classmethod
    def setUpClass(cls):
        cls.s1, cls.s2 = taps(ROM)

    @classmethod
    def tearDownClass(cls):
        if cls.samples:
            print(f'\n{cls.__name__}: {cls.samples} PCM values, largest error {cls.largest:.3g} of 3e-8 + 1.2e-7 |x|')

    def decode(self, sequence, config=STEREO, **options):
        with library.mpegh_reader(input_mode='access_unit', raw_config=config, **options) as reader:
            return list(reader.decode(payloads(sequence)))

    def check(self, blocks, expected):
        self.assertEqual(len(blocks) * N, len(expected))
        channels = len(expected[0])
        for i, block in enumerate(blocks):
            # Every AU is one untrimmed 1,024-sample frame in decode order.
            self.assertEqual((block.access_unit, block.start_sample, block.frames, block.channels),
                             (i, i * N, N, channels))
            for n in range(N):
                for ch in range(channels):
                    want = expected[i * N + n][ch]
                    # 3e-8 absolute plus one binary32 step of the output sample.
                    error = abs(block.pcm[channels * n + ch] - want) / (3e-8 + 1.2e-7 * abs(want))
                    self.assertLessEqual(error, 1., f'AU {i}, sample {n}, channel {ch}')
                    type(self).largest = max(type(self).largest, error)
            type(self).samples += channels * N

    def sequence(self, vectors, config=STEREO, **options):
        blocks = self.decode(vectors, config, **options)
        self.check(blocks, reference(frames(vectors), self.s1, self.s2))
        return blocks


class Prediction(Base):

    def test_voiced_two_channels(self):
        blocks = self.sequence(VOICED)
        # The prediction carries most of each dependent AU. Without it the
        # same payloads would be far from the decoded PCM.
        decoder = Decoder(self.s1, self.s2)
        for i, frame in enumerate(frames(VOICED)):
            _, estimates = decoder.spectra(frame)
            lines = [sum(1 for e in estimate if e) for estimate in estimates]
            if i:
                self.assertTrue(all(count > 30 for count in lines), (i, lines))
            else:
                self.assertEqual(lines, [0, 0])
        plain = reference([frame for frame in frames(VOICED)], [0] * 129, [0] * 129)
        difference = max(abs(blocks[1].pcm[2 * n + ch] - plain[N + n][ch]) for n in range(N) for ch in range(2))
        self.assertGreater(difference, .1)

    def test_previous_spectrum_only(self):
        # Keep AUs 2-4 bit-identical and change only AU 1. Their spectra
        # may differ only on lines where either history predicts.
        altered = list(VOICED)
        altered[1] = VOICED_AU1_ALT
        self.assertEqual(payloads(altered)[2:], payloads(VOICED)[2:])
        original, changed = self.sequence(VOICED), self.sequence(altered)
        first, second = Decoder(self.s1, self.s2), Decoder(self.s1, self.s2)
        for i, (a, b) in enumerate(zip(frames(VOICED), frames(altered))):
            (sa, ea), (sb, eb) = first.spectra(a), second.spectra(b)
            if i < 2:
                continue
            predicted = {k for e in (ea[0], eb[0]) for k in range(LINES) if e[k]}
            moved = {k for k in range(N) if sa[0][k] != sb[0][k]}
            self.assertTrue(moved and moved <= predicted, (i, sorted(moved - predicted)))
            self.assertEqual(sa[1], sb[1])  # The right channel is unchanged.
            self.assertNotEqual(original[i].pcm[0::2], changed[i].pcm[0::2])
            self.assertEqual(original[i].pcm[1::2], changed[i].pcm[1::2])

    def test_independent_switches_and_index_range(self):
        self.sequence(SWITCHES)

    def test_flags_below_prediction_bandwidth(self):
        self.sequence(NARROW)
        # A flag with max_sfb ending at line 132 predicts nothing: the same
        # spectra decode alike with the flag removed from the reference.
        decoder = Decoder(self.s1, self.s2)
        decoder.spectra(frames(NARROW)[0])
        _, estimates = decoder.spectra(frames(NARROW)[1])
        self.assertEqual(estimates[0], [0] * LINES)
        self.assertTrue(any(estimates[1]))

    def test_window_transitions(self):
        self.sequence(TRANSITIONS)

    def test_coded_domain_before_tns_and_stereo(self):
        self.sequence(ORDER)

    def test_saturated_and_zero_gain_histories(self):
        self.sequence(LIMITS)
        decoder = Decoder(self.s1, self.s2)
        decoder.spectra(frames(LIMITS)[0])
        left, right = decoder.history
        self.assertEqual((left.previous[17], right.previous[11]), (31775, -31775))
        self.assertEqual(left.previous[8:10], [0, 0])  # Scale 110 has zero gain.
        self.assertEqual(right.previous[5], 2048)  # q=182 uses the q=181 entry: 65527 * 32 / 1024.

    def test_full_scale_rounding(self):
        # (49152 + 18432) * 31775 + 16384 exceeds INT32_MAX. Preserve
        # the full estimate in the spectrum, clamping only its history.
        self.sequence(ROUNDING)
        decoder = Decoder(self.s1, self.s2)
        estimates = [decoder.spectra(frame)[1] for frame in frames(ROUNDING)]
        self.assertEqual([ch[2] for ch in estimates[2]], [-65536, 65536])
        self.assertEqual([ch[2] for ch in estimates[3]], [29789, -29789])

    def test_independent_reentry(self):
        # A second independent AU resets the histories. The dependent AU
        # after it matches a fresh decode, including the overlap tail.
        repeated = VOICED + VOICED
        blocks = self.sequence(repeated)
        fresh = self.decode(VOICED)
        self.assertEqual([b.pcm for b in blocks[len(VOICED) + 1:]], [b.pcm for b in fresh[1:]])

    def test_reset_trim_and_preroll(self):
        pcm = [b.pcm for b in self.decode(VOICED)]
        with library.mpegh_reader() as reader:
            # Trim all of AU 1. It still advances both FDP histories.
            blocks = list(reader.decode([raw(VOICED, {1: TRIM_WHOLE})]))
            self.assertEqual([b.frames for b in blocks], [N, 0, N, N, N])
            self.assertEqual([b.pcm for b in blocks[2:]], pcm[2:])
            reader.reset()
            data = raw(VOICED)
            blocks = list(reader.decode(data[i:i + 3] for i in range(0, len(data), 3)))
            self.assertEqual([b.pcm for b in blocks], pcm)
            reader.reset()
            blocks = list(reader.decode([raw(VOICED)], preroll=2))
            self.assertEqual([b.pcm for b in blocks], pcm[2:])

    def test_damaged_access_units(self):
        aus = payloads(VOICED)
        pcm = [b.pcm for b in self.decode(VOICED)]
        # The left fdp_spacing_index occupies bits 28-35 of each dependent
        # AU. A trailing byte leaves eight bits after the AU alignment.
        for bad in (aus[2][:4], aus[2] + b'\0'):
            with self.subTest(size=len(bad)), \
                    library.mpegh_reader(input_mode='access_unit', raw_config=STEREO) as reader:
                self.assertEqual([reader.push(au)[1].pcm for au in aus[:2]], pcm[:2])
                with self.assertRaises(ooa.Error) as error:
                    reader.push(bad)
                self.assertEqual(error.exception.status_name, 'corrupt')
                d = error.exception.diagnostic
                self.assertEqual((d['access_unit'], d['sample']), (2, 2 * N))
                with self.assertRaises(ooa.Error) as again:
                    reader.push(aus[2])
                self.assertEqual(again.exception.diagnostic, d)
                reader.reset()
                self.assertEqual([b.pcm for b in reader.decode(aus)], pcm)


class Signals(Base):
    """FDP in single-channel elements: a CICP 1 bed and object signals."""

    def estimates(self, vectors):
        decoder = Decoder(self.s1, self.s2, len(vectors[0][1].channels))
        return [decoder.spectra(frame)[1] for frame in frames(vectors)]

    def predicted_lines(self, vectors):
        return [[sum(1 for e in estimate if e) for estimate in au] for au in self.estimates(vectors)]

    def test_mono_fundamentals(self):
        # Index 0 (3.0 lines) predicts close to 44 harmonics, index 255
        # (20.8 lines) six. MONO_SWITCH predicts a grid-120 tone with
        # indices 120, 60 and 200, skips FDP in AU 4, then uses 120 again.
        for vectors, minimum in ((MONO_LOW, 80), (MONO_HIGH, 15), (MONO_SWITCH, 20)):
            with self.subTest(fdp=[c.fdp for _, f in vectors for c in f.channels]):
                blocks = self.sequence(vectors, MONO[0], **MONO[1])
                self.assertEqual([(b.cicp_layout, b.speakers, b.object_count) for b in blocks],
                                 [(1, ('C',), 0)] * len(blocks))
                self.assertEqual([b.independent for b in blocks], [True] + [False] * (len(blocks) - 1))
                lines = [au[0] for au in self.predicted_lines(vectors)]
                fdp = [f.channels[0].fdp is not None for _, f in vectors]
                self.assertEqual([count > 0 for count in lines], fdp)
                self.assertTrue(all(count >= minimum for count, on in zip(lines, fdp) if on), lines)

    def test_mono_sign_mirror(self):
        # Negated coefficients change only the sign bits. The symmetric
        # rounding of the integer predictor negates every estimate, and
        # the decoded PCM is the exact float negation.
        self.assertEqual([len(a) for a in payloads(MONO_LOW)], [len(b) for b in payloads(MONO_LOW_MIRROR)])
        mirrored = [[[-x for x in e] for e in au] for au in self.estimates(MONO_LOW)]
        self.assertEqual(self.estimates(MONO_LOW_MIRROR), mirrored)
        self.assertTrue(any(x < 0 for au in mirrored for e in au for x in e))
        self.assertTrue(any(x > 0 for au in mirrored for e in au for x in e))
        original = self.decode(MONO_LOW, MONO[0], **MONO[1])
        negated = self.sequence(MONO_LOW_MIRROR, MONO[0], **MONO[1])
        for a, b in zip(original, negated):
            self.assertEqual(list(b.pcm), [-x for x in a.pcm])

    def check_objects(self, blocks, bed, points):
        # Object k occupies interleaved slot bed + k. OAM starts at the intra
        # points, moves object 0 by (-5, +3, 0, -4) codes in AU 1 and holds.
        moved = [(points[0][0] - 5, points[0][1] + 3, points[0][2], points[0][3] - 4), *points[1:]]
        states = [points, moved] + [moved] * (len(blocks) - 2)
        for i, block in enumerate(blocks):
            self.assertEqual((block.object_count, block.bed_channels, block.cicp_layout),
                             (len(points), bed, bed))
            updates = block.object_updates
            self.assertEqual([(u.signal_index, u.begin_sample, u.end_sample) for u in updates],
                             [(bed + k, 0, N) for k in range(len(points))])
            for k, update in enumerate(updates):
                for point, state in ((update.first, states[max(i - 1, 0)][k]), (update.last, states[i][k])):
                    az, el, radius, gain = state
                    self.assertEqual((point.azimuth, point.elevation), (1.5 * az, 3 * el))
                    self.assertAlmostEqual(point.radius, 2 ** (radius / 3) / 2)
                    self.assertAlmostEqual(point.gain, 10 ** ((gain - 32) / 40))

    def test_object_signals(self):
        points = (*oam.START, oam.END[1])
        for name, vectors, bed, intra in (('OBJECTS', OBJECTS, 0, points), ('OBJECTS_BED', OBJECTS_BED, 1, points[1:])):
            with self.subTest(name):
                config, options = SIGNALS[name]
                blocks = self.sequence(vectors, config, **options)
                self.check_objects(blocks, bed, intra)
                # Each signal keeps its own history: index 200, 60 and 255 with
                # FDP absent from the last signal in AU 3.
                lines = self.predicted_lines(vectors)
                self.assertEqual(lines[0], [0, 0, 0])
                self.assertEqual([au[2] > 0 for au in lines], [False, True, True, False, True, True])
                self.assertTrue(all(au[0] > 30 and au[1] > 50 for au in lines[1:]), lines)
                # A reset restarts every history, and objects keep their slots.
                with library.mpegh_reader(input_mode='access_unit', raw_config=config, **options) as reader:
                    aus = payloads(vectors)
                    for au in aus[:3]:
                        reader.push(au)
                    reader.reset()
                    again = list(reader.decode(aus))
                self.assertEqual([b.pcm for b in again], [b.pcm for b in blocks])
                self.assertEqual([b.object_updates for b in again], [b.object_updates for b in blocks])


class Files(Base):
    def run_tool(self, data, *options, profile='mpegh-fd'):
        with tempfile.TemporaryDirectory() as tmp:
            source, target = Path(tmp) / 'input.mhas', Path(tmp) / 'out.f32le'
            source.write_bytes(data)
            result = subprocess.run([TOOL, 'decode', profile, source, target, *options],
                                    capture_output=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            return json.loads(result.stdout), target.read_bytes()

    def test_cli_matches_reader(self):
        for vectors in (VOICED, TRANSITIONS):
            expected = [struct.pack(f'<{2 * N}f', *b.pcm) for b in self.decode(vectors)]
            info, data = self.run_tool(raw(vectors))
            self.assertEqual((info['channels'], info['frames'], info['access_units']),
                             (2, len(vectors) * N, len(vectors)))
            self.assertEqual(data, b''.join(expected))
            info, data = self.run_tool(raw(vectors), '--preroll', '2')
            self.assertEqual(data, b''.join(expected[2:]))

    def test_cli_single_channel_elements(self):
        cases = [('mpegh-fd', vectors, *MONO, dict(profile='mpegh_bed_fd', channels=1, cicp_layout=1,
                                                    speakers=['C']))
                 for vectors in (MONO_LOW, MONO_SWITCH)]
        cases += [('mpegh-oam', vectors, *SIGNALS[name], dict(profile='mpegh_oam_fd', channels=3,
                                                              object_count=3 - bed, bed_channels=bed))
                  for name, vectors, bed in (('OBJECTS', OBJECTS, 0), ('OBJECTS_BED', OBJECTS_BED, 1))]
        for profile, vectors, config, options, fields in cases:
            with self.subTest(profile=profile, fields=fields):
                expected = [struct.pack(f'<{len(b.pcm)}f', *b.pcm) for b in self.decode(vectors, config, **options)]
                info, data = self.run_tool(raw(vectors, config=config), profile=profile)
                fields.update(frames=len(vectors) * N, access_units=len(vectors),
                              dependent_access_units=len(vectors) - 1, sample_rate=48000)
                self.assertEqual({k: info[k] for k in fields}, fields)
                self.assertEqual(data, b''.join(expected))


if __name__ == '__main__':
    from python_wrapper_tests import preload_sanitizer
    parser = argparse.ArgumentParser()
    parser.add_argument('library')
    parser.add_argument('python')
    parser.add_argument('tool', nargs='?')
    parser.add_argument('--rom', help='libmpegh f7ff0ac decoder/ia_core_coder_rom.c of an OOA_MPEGH_FDP build')
    args = parser.parse_args()
    preload_sanitizer(args.library)
    sys.path.insert(0, args.python)
    import ooa
    library = ooa.Library(args.library)
    TOOL, ROM = args.tool, args.rom
    suites = ['Capability'] + (['Prediction', 'Signals'] + (['Files'] if TOOL else []) if ROM else ['Availability'])
    unittest.main(argv=sys.argv[:1], defaultTest=suites)
