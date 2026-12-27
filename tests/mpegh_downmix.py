# SPDX-License-Identifier: Apache-2.0
"""Execute coded MPEG-H bed downmix matrices.

Each source slot carries its own cosine, so the PCM identifies which
source reaches which output, at which gain."""
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

from fixtures import mpegh_explicit as explicit
from fixtures import mpegh_downmix as dmx, mpegh_windows
from fixtures.mpegh_bed import LAYOUTS, audio_bits, compare, config, frames, reference
from fixtures.mpegh_fd import N, align, reference as cosine
from mpegh_bed import track
from mpegh_fd_cli import MIX, MOVIE, TRACK
from mpegh_mp4 import EARCON_CONFIG, EARCON_INFO, EARCON_LAST, SYNC, TRIM, box, earcon_pcm, packet, wrap

STEREO = ('--downmix-layout', '2')
EQ = (*STEREO, '--downmix-eq')
FIVE_ONE = (0, 1, 2, 3, 4, 5)  # L, R, C, LFE, Ls, Rs
L, R, C, LFE, LS, RS = range(6)
SEVEN_ONE = FIVE_ONE + (8, 9)
SEVEN_ONE_FOUR = (0, 1, 2, 3, 8, 9, 13, 14, 17, 18, 20, 21)
OUTPUTS = {1: (2,), 2: (0, 1), 6: FIVE_ONE, 7: FIVE_ONE + (15, 16), 12: SEVEN_ONE,
           14: FIVE_ONE + (17, 18), 18: explicit.PRESETS[18][0]}

# ITU-style fold-down: centre and surrounds at -3 dB, LFE dropped.
FOLD = {(L, 0): 0, (R, 1): 0, (C, 0): -3, (C, 1): -3, (LS, 0): -3, (RS, 1): -3}

# Every cell coded on its own, with cross feeds, quarter-dB steps,
# positive gains and a centre-type LFE sent to both sides.
ASYMMETRIC = {
    (L, 0): 2, (L, 1): -6, (R, 0): -9.5, (R, 1): -1.25,
    (C, 0): -2, (C, 1): -4.75, (LFE, 0): -10, (LFE, 1): -10,
    (LS, 0): -3.25, (LS, 1): -12, (RS, 0): -10.5, (RS, 1): -7,
}
ASYMMETRIC_CODING = dict(precision=2, maximum=2, minimum=-16, raw_compact=True, lfe_only=False,
                         raw_gains=True, separable=[False], symmetric=[False])


def mhas(cfg, aus):
    return SYNC + packet(1, cfg) + b''.join(packet(2, au) for au in aus)


def bed(extension='', speakers=FIVE_ONE):
    if speakers == FIVE_ONE:
        return mhas(config(6, extensions=extension), frames(6))
    aus = [explicit.au(speakers, i) for i in range(2)]
    return mhas(explicit.config(speakers, level=12, extensions=extension), aus)


def downmix_stream(matrix_bits, *, targets=None, speakers=FIVE_ONE, **options):
    targets = targets or [(9, 1, 2, [([0], matrix_bits)])]
    return bed(dmx.extensions((1, dmx.downmix_config(targets, **options))), speakers)


def preset_stream(source, *targets):
    entries = [(i + 9, 1, layout, [([0], bits)]) for i, (layout, bits) in enumerate(targets)]
    ext = dmx.extensions((1, dmx.downmix_config(entries)))
    return mhas(config(source, extensions=ext), frames(source))


def mix(rows, matrix):
    return [tuple(sum(x * g[o] for x, g in zip(row, matrix)) for o in range(len(matrix[0]))) for row in rows]


def template_22_2(target):
    # Compact inputs: wide, C, LFE pair, rear, front, back centre, side,
    # upper front, upper C, top, upper rear, upper side, upper back centre,
    # lower C, lower front. Columns: front, C, LFE, surround, extra pair.
    if target == 2:
        return {(row, 0) for row in range(15)}
    columns = ['03', '1', '2', '3', '0', '3', '03', '0', '0', '013', '3', '03', '3', '1', '0']
    if target == 7:
        columns[0], columns[9] = '4', '0134'
    elif target == 12:
        columns[3] = columns[5] = '4'
        columns[9] = '0134'
    elif target == 14:
        columns[7:12] = ['4'] * 5
    return {(i, int(j)) for i, row in enumerate(columns) for j in row}


def solve(rows, outputs):
    """Least-squares gains of each source plane in each output channel."""
    n = len(rows[0])
    gram = [[sum(r[a] * r[b] for r in rows) for b in range(n)] for a in range(n)]
    result = []
    for o in range(len(outputs[0])):
        system = [gram[a] + [sum(r[a] * y[o] for r, y in zip(rows, outputs))] for a in range(n)]
        for k in range(n):
            pivot = max(range(k, n), key=lambda a: abs(system[a][k]))
            system[k], system[pivot] = system[pivot], system[k]
            for a in range(n):
                if a != k:
                    f = system[a][k] / system[k][k]
                    system[a] = [x - f * y for x, y in zip(system[a], system[k])]
        result.append([system[a][n] / system[a][a] for a in range(n)])
    return [list(col) for col in zip(*result)]


class Downmix(unittest.TestCase):
    def run_tool(self, data, *options):
        with tempfile.TemporaryDirectory() as tmp:
            source, target = Path(tmp) / 'input.mhas', Path(tmp) / 'output.f32le'
            source.write_bytes(data)
            result = subprocess.run([TOOL, 'decode', 'mpegh-fd', source, target, *options], capture_output=True)
            if result.returncode:
                self.assertFalse(target.exists())
            pcm = target.read_bytes() if target.exists() else None
            return result, pcm

    def decode(self, data, *options):
        result, pcm = self.run_tool(data, *options)
        self.assertEqual(result.returncode, 0, result.stderr)
        return json.loads(result.stdout), pcm

    def reject(self, data, message, *options, code=1):
        result, _ = self.run_tool(data, *options)
        self.assertEqual(result.returncode, code, result.stdout)
        self.assertIn(message, result.stderr.decode())

    def check_gains(self, actual, expected):
        self.assertEqual([len(row) for row in actual], [len(row) for row in expected])
        for i, (got, want) in enumerate(zip(actual, expected)):
            for j, (g, w) in enumerate(zip(got, want)):
                self.assertAlmostEqual(g, w, delta=2e-7 * max(1, w), msg=(i, j))

    def check(self, data, matrix, sources, rows, *options, downmix_id=9, target=2, positions=None):
        info, pcm = self.decode(data, '--downmix-layout', str(target), *options)
        channels = len(OUTPUTS[target])
        names = LAYOUTS[target] if target in LAYOUTS else explicit.PRESETS[target][1]
        fields = dict(profile='mpegh_bed_fd', channels=channels, cicp_layout=target,
                      cicp_speakers=list(OUTPUTS[target]), speakers=list(names),
                      downmix_id=downmix_id, downmix_source_speakers=list(sources),
                      frames=len(rows))
        self.assertEqual({k: info[k] for k in fields}, fields)
        self.assertEqual(info.get('downmix_source_positions'), positions)
        self.check_gains(info['downmix_matrix'], matrix)
        output = list(struct.iter_unpack(f'<{channels}f', pcm))
        self.assertEqual(len(output), len(rows))
        for n, (got, want) in enumerate(zip(output, mix(rows, matrix))):
            for o in range(channels):
                self.assertLess(abs(got[o] - want[o]), 1e-6, (n, o))
        return output

    def test_fold_down_direction_and_lfe(self):
        rows = reference(6)
        matrix = dmx.linear(FOLD, FIVE_ONE)
        for name, coding in (('rice', {}), ('raw', dict(raw_compact=True, raw_gains=True, minimum=-4))):
            with self.subTest(coding=name):
                bits = dmx.matrix(FIVE_ONE, FOLD, **coding)
                output = self.check(downmix_stream(bits), matrix, FIVE_ONE, rows)
                # Recover each source's contribution from the PCM alone.
                found = solve(rows, output)
                for i in range(6):
                    for o in range(2):
                        self.assertAlmostEqual(found[i][o], matrix[i][o], delta=1e-4, msg=(i, o))
                self.assertEqual((found[LFE][0] < 1e-4, found[R][0] < 1e-4, found[L][1] < 1e-4),
                                 (True, True, True))

    def test_explicit_silence_within_a_connected_pair(self):
        # C -> L keeps the cell present. At 1 dB precision the last bit
        # of C -> R distinguishes the minimum gain (110) from mute (111).
        speakers = (L, R, C)
        rows = reference(3)
        for precision, db in ((0, -6), (0, None), (2, -.25), (2, None)):
            with self.subTest(precision=precision, right_db=db):
                gains = {(C, L): 0}
                if db is not None:
                    gains[C, R] = db
                expected = dmx.linear(gains, speakers)
                outputs = []
                for direct in (False, True):
                    bits = dmx.matrix(speakers, gains, minimum=-6, precision=precision,
                                      raw_compact=True, symmetric=[False], raw_gains=direct, param=3)
                    outputs.append(self.check(preset_stream(3, (2, bits)), expected, speakers, rows))
                self.assertEqual(outputs[0], outputs[1])
                if db is None:
                    self.assertTrue(all(right == 0 for _, right in outputs[0]))

    def test_every_cell_coded(self):
        # LFE is a centre-type speaker (0 degrees), so with mixing outside
        # the LFE allowed it shares the asymmetric coding of the centre.
        rows = reference(6)
        matrix = dmx.linear(ASYMMETRIC, FIVE_ONE)
        bits = dmx.matrix(FIVE_ONE, ASYMMETRIC, **ASYMMETRIC_CODING)
        output = self.check(downmix_stream(bits), matrix, FIVE_ONE, rows)
        found = solve(rows, output)
        for i in range(6):
            for o in range(2):
                self.assertAlmostEqual(found[i][o], matrix[i][o], delta=1e-4, msg=(i, o))
        # Gains apply as coded: +2 dB exceeds unity and nothing rescales the rows.
        self.assertAlmostEqual(matrix[L][0], 10 ** 0.1, places=12)
        self.assertGreater(sum(g[0] for g in matrix), 1.5)

    def test_symmetric_pairs_and_quarter_steps(self):
        # Separable but asymmetric pairs code the right side separately.
        gains = {(L, 0): -0.25, (R, 1): -0.75, (C, 0): -1.5, (C, 1): -1.5,
                 (LS, 0): -6, (RS, 1): -7.5}
        bits = dmx.matrix(FIVE_ONE, gains, precision=2, minimum=-8, param=2, separable=[True],
                          symmetric=[False], run_param=0)
        # C is a centre input: asymmetric outputs need both of its gains.
        self.check(downmix_stream(bits), dmx.linear(gains, FIVE_ONE), FIVE_ONE, reference(6))

    def test_flat_input_equalizers(self):
        # The compact front pair has separate EQs. Centre shares the right
        # channel's filter, the LFE has its own scale, and Ls bypasses EQ.
        rows = reference(6)
        mapping = (1, 0, 0, 2, None, 1)
        for p, scales in enumerate(((-3.5, 2, -1), (-9.25, 1.75, 0), (1.7, -2.3, -10.2), (-3.1, 1.4, 2.2))):
            with self.subTest(precision=p):
                # Opposite, non-adjacent peaks cancel only for the same Q and frequency.
                peaks = [(320, 1.1, 3), (320, 1.2, -2), (320, 1.2, 2), (320, 1.1, -3)]
                filters = [(scales[0], peaks), (scales[1], [(10, .05, 0), (24000, 10.6, 0)]),
                           (scales[2], [(1000, 1, 0)])]
                eq = dmx.equalizers(filters, mapping, precision=p, extended=p in (1, 2))
                bits = dmx.matrix(FIVE_ONE, ASYMMETRIC, equalizer=eq, **ASYMMETRIC_CODING)
                gains = {(i, j): db + (0 if mapping[i] is None else scales[mapping[i]])
                         for (i, j), db in ASYMMETRIC.items()}
                matrix = dmx.linear(gains, FIVE_ONE)
                data = downmix_stream(bits)
                out = self.check(data, matrix, FIVE_ONE, rows)
                self.assertEqual(self.decode(data, *EQ), self.decode(data, *STEREO))
                for actual, expected in zip(solve(rows, out), matrix):
                    for a, b in zip(actual, expected):
                        self.assertAlmostEqual(a, b, delta=1e-4)

    def test_equalizer_range_at_mirrored_inputs(self):
        # The two endpoints of the extended 0.25 dB scale use every bit
        # of its code. The linear boost exceeds the Q29 range of mpeghdec.
        eq = dmx.equalizers([(15.75, [(1000, 1, 0)]), (-16, [(1000, 1, 0)])],
                            [0, 1, None, None, None, None], extended=True)
        bits = dmx.matrix(FIVE_ONE, {(L, 0): -6, (R, 1): -6}, equalizer=eq)
        expected = dmx.linear({(L, 0): 9.75, (R, 1): -22}, FIVE_ONE)
        self.check(downmix_stream(bits), expected, FIVE_ONE, reference(6))

    def test_equalizer_selection_and_nonflat_response(self):
        eq = dmx.equalizers([(-1.25, [(500, 1, 0)])], [0, None, None, None, None, None])
        flat = dmx.matrix(FIVE_ONE, FOLD, equalizer=eq)
        expected = dmx.linear({**FOLD, (L, 0): -1.25}, FIVE_ONE)
        rows = reference(6)
        self.check(downmix_stream(flat), expected, FIVE_ONE, rows)
        for different in ((510, 1.1, -3), (500, 1.2, -3), (500, 1.1, -2.9)):
            with self.subTest(peak=different):
                shape = [(0, [(500, 1.1, 3), different])]
                eq = dmx.equalizers(shape, [0] * 6, precision=3)
                colored = dmx.matrix(FIVE_ONE, FOLD, equalizer=eq)
                self.reject(downmix_stream(colored), 'downmix equalizer', '--downmix-layout', '2')
        # A frequency-selective definition only matters if the selected
        # target assigns it. Unselected matrices retain their own bit ranges.
        definitions = [(-1.25, [(500, .3, 0)]), (0, [(320, 1, 3)])]
        eq = dmx.equalizers(definitions, [0, None, None, None, None, None])
        chosen = dmx.matrix(FIVE_ONE, FOLD, equalizer=eq)
        mono = dmx.matrix(FIVE_ONE, {(C, 0): 0}, outputs=OUTPUTS[1],
                          equalizer=dmx.equalizers(definitions, [1] * 6))
        two_targets = preset_stream(6, (2, chosen), (1, mono))
        self.check(two_targets, expected, FIVE_ONE, rows)
        selected = self.decode(two_targets, *EQ)
        self.assertNotIn('downmix_eq_bands', selected[0])
        self.assertEqual(selected, self.decode(two_targets, *STEREO))
        self.reject(two_targets, 'downmix equalizer', '--downmix-layout', '1')
        # Bound each read by the declared matrix length, including the
        # final input's truncated-binary index and a section with extra Q bits.
        payload = dmx.equalizers([(0, [(50, 1.1, 0)]), (0, [(1200, 2, 0)])], [1] * 6)
        for partial in (payload[:23], payload[:-1]):
            for flags in (STEREO, EQ):
                self.reject(downmix_stream('1' + partial), 'truncated MPEG-H downmix equalizer', *flags)

    def check_frequency(self, data, expected, *options, **fields):
        info, pcm = self.decode(data, *EQ, *options)
        fields.update(channels=2, cicp_layout=2, downmix_id=9, downmix_source_speakers=list(FIVE_ONE),
                      frames=len(expected))
        self.assertEqual({k: info[k] for k in fields}, fields)
        self.check_gains(info['downmix_matrix'], dmx.frequency_matrix())
        self.check_gains(info['downmix_eq_bands'], dmx.frequency_bands())
        compare(2, pcm, expected)

    def test_active_coherent_sources(self):
        # All input paths carry one shared waveform. The ratio of summed
        # powers to mixed power is constant at every bin of every window.
        # Two matched channels reduce by 3 dB. Partial cancellation and
        # twelve matched channels reach opposite sides of the gain limiter.
        dry = reference(2)
        for layout, invert, last_db, correction in (
                (2, False, 0, 2**-.5), (2, True, -3, 10**.4), (19, False, 0, 10**-.5)):
            inputs = dmx.STEREO if layout == 2 else SEVEN_ONE_FOUR
            count = len(inputs)
            routes = {(i, 0): 0 for i in range(count)}
            routes[count-1, 0] = last_db
            bits = dmx.matrix(inputs, routes, outputs=(2,), symmetric=[False], lfe_only=False)
            aus = []
            for i in range(2):
                tone = audio_bits(2, i, sequence='S', frequencies=(4,))
                other = tone[:-2] + str(int(tone[-2]) ^ invert) + tone[-1]
                aus.append(align(str(1-i) + tone * (count-1) + other))
            uncorrected = count-1 + (-1 if invert else 1)*10**(last_db/20)
            reference_rows = [(x * uncorrected * correction,) for x, _ in dry]
            for kind in (1, 2):
                with self.subTest(layout=layout, invert=invert, kind=kind):
                    config_bits = dmx.downmix_config([(9, 1, 1, [([0], bits)])], kind=kind, passive=False)
                    cfg = config(layout, sequence='S' * count, extensions=dmx.extensions((1, config_bits)))
                    info, pcm = self.decode(mhas(cfg, aus), '--active-downmix', '--downmix-layout', '1')
                    self.assertTrue(info['active_downmix'])
                    self.check_gains(info['downmix_matrix'], dmx.linear(routes, inputs, (2,)))
                    compare(1, pcm, reference_rows)

    def test_active_tool_boundaries(self):
        matrix = dmx.matrix(FIVE_ONE, FOLD)
        active = (*STEREO, '--active-downmix')
        self.reject(downmix_stream(matrix, passive=False, phase_align=1), 'phase alignment', *active)
        self.reject(downmix_stream(matrix, passive=False, immersive=True), 'immersive downmix', *active)
        self.reject(bed(dmx.frequency_eq(active=True)), 'downmix equalizer', *active)

    def test_groups_share_output_energy(self):
        # Three identical L/R waveforms, but two different matrices.
        # The active correction is the root sum of squared path gains
        # across all groups, not the sum of three independent corrections.
        paths = ({(0, 0): 0, (1, 1): -3}, {(0, 0): -6, (1, 1): 0})
        a, b = [dmx.matrix(dmx.STEREO, gains, symmetric=[False]) for gains in paths]
        assignments = [([2, 0], a), ([1], b)]
        matrix = [row for i in (0, 1, 0) for row in dmx.linear(paths[i], dmx.STEREO)]
        units = []
        for i in range(2):
            pair = audio_bits(2, i, sequence='P')
            units.append(align(str(1-i) + (f'{len(pair):016b}' + pair) * 3))
        for active in (False, True):
            flags = (*STEREO, '--active-downmix') if active else STEREO
            power = 2 if active else 1
            gains = [sum(g ** power for g in column) ** (1 / power) for column in zip(*matrix)]
            expected = [(x * gains[0], y * gains[1]) for x, y in reference(2)]
            for routes in (assignments, assignments[::-1]):
                cfg = dmx.grouped_config((2, 2, 2), routes, lengths=True, active=active)
                info, pcm = self.decode(mhas(cfg, units), *flags)
                self.assertEqual(info['downmix_source_speakers'], [0, 1] * 3)
                self.check_gains(info['downmix_matrix'], matrix)
                compare(2, pcm, expected)

    def test_middle_group_equalizer_and_preroll(self):
        cfg, units = dmx.grouped_eq(preroll=True)
        info, pcm = self.decode(mhas(cfg, units), *EQ)
        self.assertEqual(info['downmix_source_speakers'], [0, 1, *FIVE_ONE, 0, 1])
        unity = [[1.] * 58] * 2
        self.check_gains(info['downmix_eq_bands'], unity + dmx.frequency_bands() + unity)
        # The outer pairs use bins 10 through 13, the same four tones
        # as slots 6 through 9 of the direct CICP 19 reference.
        dry = reference(19, preroll=True)
        response = dmx.frequency_output(preroll=True)
        expected = [(l + (row[6]+row[8]) * 10**(-3/20), r + (row[7]+row[9]) * 10**(-6/20))
                    for row, (l, r) in zip(dry, response)]
        compare(2, pcm, expected)
        self.reject(mhas(cfg, units), 'downmix equalizer', *STEREO)
        for codec in (b'mhm1', b'mha1'):
            if codec == b'mha1':
                samples = units
                boxes = box(b'mhaC', bytes([1, cfg[0], 2, 0, len(cfg)]) + cfg)
            else:
                samples = [mhas(cfg, units[:1]), packet(2, units[1])]
                boxes = b''
            for start in (None, 2**35):
                data, _ = wrap(*samples, codec=codec, boxes=boxes, start=start, sync=[True, False],
                               edits=[(127, (start or 0)+N-37)], edit_version=1)
                self.assertEqual(self.decode(data, *EQ, *TRACK)[1], pcm)
                compare(2, self.decode(data, *EQ, *MOVIE)[1], expected[N-37:N+90])

    def test_shared_matrix_uses_each_groups_template(self):
        # One coded matrix, no deviations from the template. The two
        # extra pairs feed surrounds for CICP 12 and fronts for CICP 14.
        common = {(i, i): 0 for i in range(6)}
        rear = {**common, (6, LS): -3, (7, RS): -3}
        upper = {**common, (6, L): -3, (7, R): -3}
        template = {(i, i) for i in range(4)} | {(4, 3)}
        bits = dmx.matrix(SEVEN_ONE, rear, outputs=FIVE_ONE, template=template)
        cfg = dmx.grouped_config((12, 14), [([1, 0], bits)], reference=12, target=6, level=0x12)
        units = [align(str(1-i) + audio_bits(12, i) + audio_bits(14, i)) for i in range(2)]
        sources = SEVEN_ONE + FIVE_ONE + (17, 18)
        gains = dmx.linear(rear, SEVEN_ONE, FIVE_ONE) + dmx.linear(upper, FIVE_ONE + (17, 18), FIVE_ONE)
        rows = [a + b for a, b in zip(reference(12), reference(14))]
        self.check(mhas(cfg, units), gains, sources, rows, target=6)

    def test_group_matrix_coverage(self):
        pair = dmx.matrix(dmx.STEREO, {(0, 0): 0, (1, 1): 0})
        units = [align(str(1-i) + audio_bits(2, i, sequence='P') * 2) for i in range(2)]
        for routes, message in (
                ([([1], pair)], 'missing MPEG-H downmix matrix'),
                ([([0, 1], pair), ([1], pair)], 'ambiguous MPEG-H downmix matrix'),
                ([([0], pair), ([1], pair[:-1])], 'truncated MPEG-H downmix'),
                ([([0], pair), ([1], pair + '0')], 'invalid MPEG-H downmix matrix length')):
            self.reject(mhas(dmx.grouped_config((2, 2), routes), units), message, *STEREO)
        valid = mhas(dmx.grouped_config((2, 2), [([1, 0], pair)], active=True), units)
        self.reject(valid, 'loudspeaker assignment')
        self.reject(valid, 'active downmix', *STEREO)
        # The first pair straddles two nominal one-channel groups.
        mono = dmx.matrix((2,), {(0, 0): -3, (0, 1): -3})
        cfg = dmx.grouped_config((1, 1, 2), [([0, 1], mono), ([2], pair)], sequence='PP')
        self.reject(mhas(cfg, units), 'pair across groups', *STEREO)

    def test_downmix_matrix_set_ids(self):
        matrices = [([0], dmx.matrix(FIVE_ONE, FOLD))]
        for targets in ([(0, 1, 2, matrices)], [(127, 1, 2, matrices)],
                        [(9, 0, 1, []), (9, 1, 2, matrices)]):
            self.reject(downmix_stream(None, targets=targets), 'invalid MPEG-H downmix ID', *STEREO)

    def test_frequency_eq_startup_and_drain(self):
        # One AU drains from its own MDCT overlap. With a successor, the
        # last hop of that same AU also depends on the next spectrum.
        cfg = config(6, extensions=dmx.frequency_eq())
        first, second = frames(6)
        self.check_frequency(mhas(cfg, [first]), dmx.frequency_output(1), access_units=1)
        data = mhas(cfg, [first, second])
        self.check_frequency(data, dmx.frequency_output(), access_units=2, dependent_access_units=1)
        _, kept = self.decode(data, '--downmix-eq', '--preroll', '1', '--downmix-layout', '2')
        compare(2, kept, dmx.frequency_output()[N:])
        self.assertEqual(self.decode(data), self.decode(bed()))
        self.reject(data, 'downmix equalizer', '--downmix-layout', '2')
        self.reject(data, '--downmix-eq requires --downmix-layout', '--downmix-eq', code=2)
        self.reject(data, 'no audio after preroll', *EQ, '--preroll', '2')
        self.reject(data + TRIM, 'missing MPEG-H frame after audio truncation', *EQ)
        self.reject(data + packet(17, b'\x84\x01') + packet(2, first), 'truncation exceeds frame', *EQ)

    def test_frequency_eq_short_window_drain(self):
        # The second AU has eight short windows with coefficients up to
        # bin 127. Only the left input gets the high-frequency boost.
        filters = [(0, [(180, 3.2, -6), (23000, 5.1, 6)])]
        mapping = (0, None)
        eq = dmx.equalizers(filters, mapping)
        bits = dmx.matrix((0, 1), {(0, 0): -3, (1, 0): -3}, outputs=(2,), equalizer=eq)
        ext = dmx.extensions((1, dmx.downmix_config([(11, 1, 1, [([0], bits)])])))
        cfg = config(2, sequence='P', extensions=ext)
        # Select KBD on the independent long-start and following short AU.
        aus = [bytes([au[0] | 1]) + au[1:] for au in mpegh_windows.FRAMES[6:8]]
        blocks = [(shape, True, tuple(map(mpegh_windows.spectrum, terms)))
                  for _, _, shape, terms in mpegh_windows.UNITS[6:8]]
        source = mpegh_windows.synthesize(blocks + [('long', True, ([0] * N, [0] * N))])
        left, right = zip(*source[:2*N+256])
        bands = dmx.frequency_bands(filters, mapping)
        filtered = dmx.filter_input(left, bands[0])
        expected = [((x + y) * 10**(-3/20),) for x, y in zip(filtered, right)]
        info, pcm = self.decode(mhas(cfg, aus), '--downmix-layout', '1', '--downmix-eq')
        self.check_gains(info['downmix_eq_bands'], bands)
        compare(1, pcm, expected)

    def test_frequency_eq_track_and_movie(self):
        for codec in (b'mhm1', b'mha1'):
            bare = codec == b'mha1'
            samples, ticks, boxes, _ = track(6, bare, extensions=dmx.frequency_eq())
            # The embedded AU in mha1 primes both synthesis and the first
            # window. mhm1 conceals the leading 96 and trailing 79 samples.
            expected = dmx.frequency_output(preroll=True) if bare else dmx.frequency_output()[96:-79]
            middle = ticks[0]
            origin = 2**40 + 3
            last = expected[-47:]
            edited = last + [(0., 0.)] * 7 + expected[middle-23:middle+8] + last
            edits = [(47, origin + len(expected) - 47), (7, -1), (31, origin + middle - 23),
                     (47, origin + len(expected) - 47)]
            with self.subTest(codec=codec):
                data, _ = wrap(*samples, codec=codec, boxes=boxes, ticks=ticks, sync=[True, False],
                               start=origin, edits=edits, edit_version=1)
                self.check_frequency(data, expected, *TRACK, access_units=2, embedded_preroll_units=int(bare))
                self.check_frequency(data, expected[middle:], *TRACK, '--preroll', '1', access_units=1)
                self.check_frequency(data, edited, *MOVIE, decoded_access_units=2, empty_edit_frames=7)
                # A wrong final duration must still fail at EOF.
                bad, _ = wrap(*samples, codec=codec, boxes=boxes, ticks=[middle, ticks[1] - 1],
                              sync=[True, False], edits=[])
                self.reject(bad, 'sample duration disagrees', *EQ, *MOVIE)

    def test_frequency_eq_later_sync_sample(self):
        # Re-entering at another sync sample keeps the actual predecessor
        # (second spectrum), even though AudioPreRoll carries the first.
        samples, _, boxes, _ = track(6, True, extensions=dmx.frequency_eq())
        stream, _ = wrap(*(samples * 2), codec=b'mha1', boxes=boxes, sync=[True, False] * 2)
        self.check_frequency(stream, dmx.frequency_output(4, preroll=True), *TRACK, access_units=4)
        # AU 2 is dependent. The delayed output's sync status belongs to AU 1.
        bad, _ = wrap(*samples, codec=b'mha1', boxes=boxes, sync=[True, True])
        self.reject(bad, 'independent mha1 sync sample', *EQ, *TRACK)

    def test_active_earcon_drain_without_eq(self):
        # One input per output makes the active energy ratio unity. Only
        # the last AU has a cue, so its offset identifies the delayed block.
        bits = dmx.matrix(FIVE_ONE, {(L, 0): 0, (R, 1): 0})
        matrix = dmx.downmix_config([(9, 1, 2, [([0], bits)])], passive=False)
        cfg = packet(1, config(6, extensions=dmx.extensions((1, matrix))))
        first, last = (packet(2, au) for au in frames(6))
        cue = EARCON_INFO + EARCON_CONFIG + EARCON_LAST + earcon_pcm(7, 0, '1000f800')
        movie, _ = wrap(cfg + first, TRIM + cue + last, ticks=[N, N-96],
                        sync=[True, False], start=91, edits=[])
        info, pcm = self.decode(movie, *STEREO, '--active-downmix', *MOVIE, *MIX)
        self.assertTrue(info['active_downmix'])
        self.assertNotIn('downmix_eq_bands', info)
        self.assertEqual((info['earcon_packets'], info['earcon_source_frames']), (1, 7))
        dry = reference(6)
        expected = [row[:2] for row in dry[:N] + dry[N+96:]]
        for i in range(N, N+7):
            l, r = expected[i]
            expected[i] = l + 1/8, r - 1/16
        compare(2, pcm, expected)

    def test_frequency_eq_earcon_timing(self):
        # A fully trimmed AU feeds the filter but consumes no cue or gain
        # transition. Two different cues identify the delayed AU and the drain.
        cfg = packet(1, config(6, extensions=dmx.frequency_eq()))
        first, second = (packet(2, au) for au in frames(6))
        cue = EARCON_INFO + EARCON_CONFIG
        samples = [cfg + TRIM + cue + earcon_pcm(N-96, 24, '1000f800') + first,
                   packet(17, b'\xa4\0') + second,
                   cfg + packet(17, b'\x80\x4f') + cue + EARCON_LAST + earcon_pcm(7, 0, 'f0000800') + first]
        rows = dmx.frequency_output(3)
        expected = []
        middle = 10**(-6/20)
        for block, start, end, count, sign in ((rows[96:N], 1, middle, N-96, 1),
                                               (rows[2*N:-79], middle, 1, 7, -1)):
            for n, (left, right) in enumerate(block):
                gain = start + (end - start) * n / len(block)
                level = sign / 8 if n < count else 0
                expected.append((left * gain + level, right * gain - level / 2))
        raw = b''.join(samples)
        self.check_frequency(raw, expected, *MIX, access_units=2, earcon_packets=2, earcon_source_frames=N-96+7)
        data, _ = wrap(*samples, ticks=[N-96, 0, N-79], sync=[True, False, True], edits=[])
        self.check_frequency(data, expected, *MOVIE, *MIX, access_units=2, decoded_access_units=3)
        # External pre-roll counts the concealed AU, too.
        self.check_frequency(raw, expected[N-96:], *MIX, '--preroll', '2', access_units=1)

    def test_height_bed_multiple_targets(self):
        # 7.1.4 has rears before sides. 7.1 has surrounds before rears.
        # Send the front and rear heights to different pairs at different
        # levels, preserve LFE and choose the second of two coded matrices.
        src = SEVEN_ONE_FOUR
        gains = {(i, o): 0 for i, o in enumerate((0, 1, 2, 3, 6, 7, 4, 5))}
        gains.update({(8, 0): -6, (9, 1): -6, (10, 4): -3, (11, 5): -3})
        mono = {(i, 0): -i for i in range(len(src)) if i != LFE}
        one = dmx.matrix(src, mono, outputs=OUTPUTS[1], minimum=-12, symmetric=[False],
                         raw_compact=True, raw_gains=True)
        eight = dmx.matrix(src, gains, outputs=SEVEN_ONE, run_param=2)
        data = preset_stream(19, (1, one), (12, eight))
        rows = reference(19)
        self.check(data, dmx.linear(mono, src, OUTPUTS[1]), src, rows, target=1)
        matrix = dmx.linear(gains, src, SEVEN_ONE)
        out = self.check(data, matrix, src, rows, target=12, downmix_id=10)
        for i, row in enumerate(solve(rows, out)):
            for o, value in enumerate(row):
                self.assertAlmostEqual(value, matrix[i][o], delta=1e-4, msg=(i, o))

    def test_explicit_bed_to_height_target(self):
        # A 16-by-14 matrix needs all three length fields. Cross-feeds
        # distinguish the two rear angles and the target's centre heights.
        src, dst = explicit.INDICES, OUTPUTS[18]
        gains = {(i, j): -((7*i + 3*j + 2*i*j + 5) % 48) / 4
                 for i in range(len(src)) for j in range(len(dst)) if (i + 2*j) % 5}
        flags = [False] * len(dmx.compact(dst))
        bits = dmx.matrix(src, gains, outputs=dst, separable=flags, symmetric=flags,
                          lfe_only=False, raw_compact=True, raw_gains=True, precision=2, minimum=-12)
        ext = dmx.extensions((1, dmx.downmix_config([(9, 1, 18, [([0], bits)])])))
        data = mhas(explicit.config(src, extensions=ext), explicit.FRAMES)
        self.check(data, dmx.linear(gains, src, dst), src, explicit.reference(src), target=18)

    def test_compact_templates_to_five_one(self):
        # The additional wide, rear or height pair predicts different
        # destinations. Flip one predicted front path off and add C -> L/R.
        common = {(i, i) for i in range(4)}
        for layout, pair, predicted in ((7, (15, 16), (0, 3)), (12, (8, 9), (3,)), (14, (17, 18), (0,))):
            src = FIVE_ONE + pair
            template = common | {(4, o) for o in predicted}
            routes = {(i, i): 0 for i in (C, LS, RS)}
            routes.update({(C, L): -3, (C, R): -3})
            for o in predicted:
                left = L if o == 0 else LS
                routes[6, left] = routes[7, left + 1] = -4 - o
            # Test LFE as a separate presence bit and as an ordinary
            # template cell. In the latter case disable LFE and route
            # its input to C instead.
            for lfe_only in (True, False):
                with self.subTest(layout=layout, lfe_only=lfe_only):
                    gains = {**routes, (LFE, LFE if lfe_only else C): 0 if lfe_only else -8}
                    bits = dmx.matrix(src, gains, outputs=FIVE_ONE, template=template, lfe_only=lfe_only)
                    matrix = dmx.linear(gains, src, FIVE_ONE)
                    self.check(preset_stream(layout, (6, bits)), matrix, src, reference(layout), target=6)

    def test_compact_templates_from_22_2(self):
        source = explicit.CICP_13
        frames = [explicit.au(source, k) for k in (0, 1)]
        rows = explicit.reference(source)
        # Excite one channel per independent AU, then isolate its synthesis
        # tail in a silent AU. Both low-frequency positions share azimuths
        # with lower speakers but must retain independent matrix rows.
        silent = explicit.au(source, 0, solo=-1)
        probes = [au for i in range(len(source)) for au in (explicit.au(source, 0, solo=i), silent)]
        pulses = [cosine([([(1, -2, 164+i)],), ([],)]) for i in range(len(source))]
        for target in (2, 6, 7, 12, 14):
            outputs = OUTPUTS[target]
            asymmetric = [False] * len(dmx.compact(outputs))
            for isolated in (False, True):
                with self.subTest(target=target, isolated=isolated):
                    gains = {(i, j): -((i + 3*j) % 8) for i, src in enumerate(source)
                             for j, out in enumerate(outputs)
                             if not isolated or (src in (26, 36)) == (out == 3)}
                    payload = dmx.matrix(source, gains, outputs=outputs, lfe_only=isolated,
                                         separable=asymmetric, symmetric=asymmetric,
                                         template=template_22_2(target))
                    ext = dmx.extensions((1, dmx.downmix_config([(9, 1, target, [([0], payload)])])))
                    cfg = explicit.config(source, preset=13, level=14, extensions=ext)
                    matrix = dmx.linear(gains, source, outputs)
                    self.check(mhas(cfg, frames), matrix, source, rows, target=target)
                    if not isolated:
                        _, pcm = self.decode(mhas(cfg, probes), '--downmix-layout', str(target))
                        actual = struct.iter_unpack(f'<{len(outputs)}f', pcm)
                        for speaker, route, pulse in zip(source, matrix, pulses):
                            for x, in pulse:
                                error = max(abs(y - x*g) for y, g in zip(next(actual), route))
                                self.assertLess(error, 1e-7, (speaker, target))
                        self.assertIsNone(next(actual, None))

    def test_explicit_22_2(self):
        # The two LFE gains are independent of each other and the lower pair.
        src = explicit.CICP_13[::-1]
        gains = {(src.index(26), LFE): -3, (src.index(36), LFE): -6,
                 (src.index(27), L): 0, (src.index(28), R): 0, (src.index(29), C): 0}
        bits = dmx.matrix(src, gains, outputs=FIVE_ONE, symmetric=[True, True, False, True])
        ext = dmx.extensions((1, dmx.downmix_config([(9, 1, 6, [([0], bits)])])))
        frames = [explicit.au(src, i) for i in range(2)]
        flex = explicit.flexible(*((i, False) for i in src))
        cfg = explicit.config(src, level=14, group=flex, extensions=ext)
        self.check(mhas(cfg, frames), dmx.linear(gains, src, FIVE_ONE), src, explicit.reference(src), target=6)

        # Only the channel group's own CICP number authorizes a template,
        # even for an explicit list in canonical order.
        src = explicit.CICP_13
        gains = {(src.index(27), L): 0, (src.index(28), R): 0}
        bits = dmx.matrix(src, gains, outputs=FIVE_ONE, template=template_22_2(6))
        ext = dmx.extensions((1, dmx.downmix_config([(9, 1, 6, [([0], bits)])])))
        frames = [explicit.au(src, i) for i in range(2)]
        cfg = explicit.config(src, level=14, group=f'00{13:06b}', extensions=ext)
        self.check(mhas(cfg, frames), dmx.linear(gains, src, FIVE_ONE), src, explicit.reference(src), target=6)
        flex = explicit.flexible(*((i, False) for i in src))
        cfg = explicit.config(src, level=14, preset=13, group=flex, extensions=ext)
        self.reject(mhas(cfg, frames), 'downmix compact template', '--downmix-layout', '6')

    def test_22_2_mono_requires_explicit_routes(self):
        # Mono is a valid passive output, but has no template for CICP 13.
        source = explicit.CICP_13
        gains = {(21, 0): 0}  # Lower centre only.
        frames = [explicit.au(source, k) for k in (0, 1)]

        def stream(template):
            bits = dmx.matrix(source, gains, outputs=OUTPUTS[1], template=template)
            ext = dmx.extensions((1, dmx.downmix_config([(9, 1, 1, [([0], bits)])])))
            return mhas(explicit.config(source, preset=13, level=14, extensions=ext), frames)

        self.check(stream(()), dmx.linear(gains, source, OUTPUTS[1]), source, explicit.reference(source), target=1)
        self.reject(stream({(13, 0)}), 'downmix compact template', '--downmix-layout', '1')

    def test_group_controls_template_selection(self):
        # The reference and the channel group agree in both cases. Only
        # the group's own description determines whether it has a CICP ID.
        template = {(i, i) for i in range(4)} | {(4, 3)}
        routes = {(i, i): 0 for i in range(6)}
        routes.update({(6, LS): -3, (7, RS): -3})
        bits = dmx.matrix(SEVEN_ONE, routes, outputs=FIVE_ONE, template=template)
        ext = dmx.extensions((1, dmx.downmix_config([(9, 1, 6, [([0], bits)])])))
        aus = [explicit.au(SEVEN_ONE, i) for i in range(2)]
        cfg = explicit.config(SEVEN_ONE, group=f'00{12:06b}', extensions=ext)
        self.check(mhas(cfg, aus), dmx.linear(routes, SEVEN_ONE, FIVE_ONE), SEVEN_ONE,
                   explicit.reference(SEVEN_ONE), target=6)
        flexible = explicit.flexible((L, True), (C, False), (LFE, False), (LS, True), (8, True))
        cfg = explicit.config(SEVEN_ONE, preset=12, group=flexible, extensions=ext)
        self.reject(mhas(cfg, aus), 'downmix compact template', '--downmix-layout', '6')

    def test_flexible_unpaired_speakers(self):
        # +30 on the floor and -30 overhead are single inputs. Pairing by
        # azimuth alone would consume fewer gains and swap the feeds.
        src = (0, 18, 10, 3, 21, 20)
        layout = explicit.flexible(((30, 0), False), ((-30, 35), False),
                                   (10, False), (3, False), ((-135, 35), True))
        gains = {(0, 0): -1, (0, 1): -3, (1, 0): -5, (1, 1): -2,
                 (2, 0): -3, (2, 1): -3, (4, 1): -7, (5, 0): -7}
        bits = dmx.matrix(src, gains, full_single=True)
        ext = dmx.extensions((1, dmx.downmix_config([(9, 1, 2, [([0], bits)])])))
        cfg = explicit.config(src, layout=layout, extensions=ext)
        data = mhas(cfg, [explicit.au(src, i) for i in range(2)])
        self.check(data, dmx.linear(gains, src), src, explicit.reference(src))

    def test_flexible_matrix_geometry(self):
        # A right-first pair, two unpaired speakers, LFE and centre. Encode
        # with a known layout of the same compact shape. The two single
        # speakers share opposite azimuths but differ in elevation.
        src = (1, 0, 17, 21, 3, 2)
        gains = {(0, 1): -1, (1, 0): -1, (2, 0): -2, (2, 1): -5, (3, 0): -3, (3, 1): -4,
                 (4, 0): -6, (4, 1): -6, (5, 0): 0, (5, 1): 0}
        bits = dmx.matrix(src, gains, full_single=True, lfe_only=False)
        ext = dmx.extensions((1, dmx.downmix_config([(9, 1, 2, [([0], bits)])])))
        aus = [explicit.au(src, i) for i in range(2)]
        for az, precise in ((35, False), (31, True)):
            layout = explicit.flexible(((-az, 5), True), ((az, 30), False), ((-az, 35), False),
                                       ((0, -15, True), False), (2, False), precise=precise)
            cfg = explicit.config(src, layout=layout, extensions=ext)
            positions = [dict(azimuth=a, elevation=e, lfe=e == -15)
                         for a, e in ((-az, 5), (az, 5), (az, 30), (-az, 35), (0, -15))] + [None]
            data = mhas(cfg, aus)
            self.check(data, dmx.linear(gains, src), [None] * 5 + [2], explicit.reference(src), positions=positions)
            self.reject(data, 'loudspeaker assignment')

    def test_two_rear_heights_per_side(self):
        # CICP 20 and 30 both use Tbl for delivery. Matrix rows identify
        # them independently at +135 and +110 degrees.
        src = (20, 21, 30, 31)
        gains = {(0, 0): 0, (1, 1): 0, (2, 0): -6, (3, 1): -6}
        bits = dmx.matrix(src, gains)
        ext = dmx.extensions((1, dmx.downmix_config([(9, 1, 2, [([0], bits)])])))
        aus = [explicit.au(src, i) for i in range(2)]
        cfg = explicit.config(src, group=explicit.flexible((20, True), ((110, 35), True)), extensions=ext)
        self.check(mhas(cfg, aus), dmx.linear(gains, src), src, explicit.reference(src))
        repeated = explicit.config((20, 21, 20, 21), extensions=ext)
        self.reject(mhas(repeated, aus), 'repeated source speaker', '--downmix-layout', '2')

    def test_explicit_speaker_order(self):
        # The compact view follows the coded speaker list, so rows follow PCM order.
        speakers = (5, 4, 3, 2, 1, 0)
        position = {s: k for k, s in enumerate(speakers)}
        gains = {(position[s], o): g for (s, o), g in ASYMMETRIC.items()}
        bits = dmx.matrix(speakers, gains, **ASYMMETRIC_CODING)
        rows = explicit.reference(speakers)
        self.check(downmix_stream(bits, speakers=speakers), dmx.linear(gains, speakers), speakers, rows)

    def test_flexible_speaker_order(self):
        # Mirrored pairs expand right first. Place LFE before centre to
        # make a mistaken canonical order visible on both output planes.
        speakers = (R, L, LFE, C, RS, LS)
        gains = {(speakers.index(s), o): g for (s, o), g in ASYMMETRIC.items()}
        bits = dmx.matrix(speakers, gains, **ASYMMETRIC_CODING)
        ext = dmx.extensions((1, dmx.downmix_config([(9, 1, 2, [([0], bits)])])))
        aus = [explicit.au(speakers, i) for i in range(2)]
        layout = explicit.flexible(((-30, 0), True), (3, False), (2, False), ((-110, 0), True))
        for placement in ("layout", "group"):
            with self.subTest(placement=placement):
                cfg = explicit.config(speakers, level=12, extensions=ext, **{placement: layout})
                self.check(mhas(cfg, aus), dmx.linear(gains, speakers), speakers, explicit.reference(speakers))

    def test_track_trim_preroll_and_edits(self):
        self.check_edits(6, FIVE_ONE, 2, ASYMMETRIC, **ASYMMETRIC_CODING)
        gains = {(i, i): 0 for i in range(6)}
        gains.update({(6, LS): -3, (7, RS): -3})
        self.check_edits(12, SEVEN_ONE, 6, gains, template={(i, i) for i in range(4)} | {(4, 3)})

    def check_edits(self, layout, sources, target, gains, **coding):
        # The first target uses rules. Only the second has a matrix.
        bits = dmx.matrix(sources, gains, outputs=OUTPUTS[target], **coding)
        matrix = dmx.linear(gains, sources, OUTPUTS[target])
        targets = [(4, 0, 1, []), (12, 1, target, [([0], bits)])]
        extension = dmx.extensions((1, dmx.downmix_config(targets)))
        for codec in (b'mhm1', b'mha1'):
            samples, ticks, boxes, rows = track(layout, codec == b'mha1', extensions=extension)
            # mhm1 trims the AUs, mha1 supplies overlap via AudioPreRoll.
            # Revisit the second AU after a cut across the AU boundary.
            edge = ticks[0]
            repeat = rows[edge+13:edge+60]
            edited = repeat + [(0.,) * len(sources)] * 7 + rows[edge-23:edge+8] + repeat
            for start in (None, 2**40 + 3):
                with self.subTest(layout=layout, codec=codec, start=start):
                    t = (start or 0) + edge
                    edits = [(47, t + 13), (7, -1), (31, t - 23), (47, t + 13)]
                    data, _ = wrap(*samples, codec=codec, boxes=boxes, ticks=ticks, start=start,
                                   sync=[True, False], edits=edits, edit_version=int(start is not None))
                    self.check(data, matrix, sources, rows, *TRACK, downmix_id=12, target=target)
                    self.check(data, matrix, sources, edited, *MOVIE, downmix_id=12, target=target)

    def test_without_selection(self):
        # The instructions do not change the decoded bed unless a target is chosen.
        data = downmix_stream(dmx.matrix(FIVE_ONE, FOLD))
        info, pcm = self.decode(data)
        self.assertEqual((info['channels'], info['cicp_layout']), (6, 6))
        self.assertNotIn('downmix_id', info)
        self.assertEqual(pcm, self.decode(bed())[1])

    def test_last_pair_truncation(self):
        # An extra input pair requires another presence bit. A matrix
        # truncated in that pair's gain must fail before emitting PCM.
        gains = {**FOLD, (6, 0): -5, (7, 1): -5}
        stereo = dmx.matrix(SEVEN_ONE, gains, raw_compact=True)
        self.check(preset_stream(12, (2, stereo)), dmx.linear(gains, SEVEN_ONE), SEVEN_ONE, reference(12))
        self.reject(preset_stream(12, (2, stereo[:-1])), 'truncated MPEG-H downmix gain', '--downmix-layout', '2')

    def test_unsupported_targets(self):
        bits = dmx.matrix(FIVE_ONE, FOLD)
        cases = [
            (bed(), 'without downmix configuration', {}),
            (downmix_stream(bits, targets=[(9, 1, 5, [([0], bits)])]), 'downmix target layout', {}),
            (downmix_stream(bits, targets=[(9, 0, 2, [])]), 'rule-based downmix', {}),
            (downmix_stream(bits, targets=[(9, 1, 2, [([0], bits)]), (10, 1, 2, [([0], bits)])]),
             'ambiguous MPEG-H downmix target layout', {}),
            (downmix_stream(bits, targets=[(9, 1, 2, [([0], bits), ([0], bits)])]),
             'ambiguous MPEG-H downmix matrix', {}),
            (downmix_stream(bits, passive=False), 'active downmix', {}),
            (downmix_stream(bits, kind=1), 'active downmix', {}),
            (downmix_stream(bits, immersive=True), 'immersive downmix', {}),
            (downmix_stream(bits, kind=0), 'rule-based downmix', {}),
            (downmix_stream(dmx.matrix(FIVE_ONE, FOLD, template={(0, 0)})), 'downmix compact template', {}),
            (downmix_stream(bits + '0'), 'invalid MPEG-H downmix matrix length', {}),
            (downmix_stream(bits[:-1]), 'truncated MPEG-H downmix', {}),
        ]
        for data, message, _ in cases:
            with self.subTest(message=message):
                self.reject(data, message, '--downmix-layout', '2')

        templated = dmx.matrix(SEVEN_ONE_FOUR, {}, outputs=FIVE_ONE, template={(0, 0)})
        self.reject(preset_stream(19, (6, templated)), 'downmix compact template', '--downmix-layout', '6')
        for layout in (6, 12, 13):
            self.reject(preset_stream(6, (layout, bits)), 'downmix layout pair', '--downmix-layout', str(layout))
        # A matrix for a group that does not exist is invalid in any mode.
        bad = downmix_stream(bits, targets=[(9, 1, 2, [([1], bits)])])
        self.reject(bad, 'invalid MPEG-H downmix signal group')
        for invalid in ('0', '64'):
            self.reject(downmix_stream(bits), 'downmix target layout', '--downmix-layout', invalid, code=2)


if __name__ == '__main__':
    TOOL = sys.argv.pop(1)
    unittest.main()
