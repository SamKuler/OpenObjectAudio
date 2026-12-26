# SPDX-License-Identifier: Apache-2.0
"""Execute coded MPEG-H 5.1 to stereo bed downmix matrices.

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
from fixtures import mpegh_downmix as dmx
from fixtures.mpegh_bed import config, frames, reference
from mpegh_bed import track
from mpegh_fd_cli import MOVIE, TRACK
from mpegh_mp4 import SYNC, packet, wrap

FIVE_ONE = (0, 1, 2, 3, 4, 5)  # L, R, C, LFE, Ls, Rs
L, R, C, LFE, LS, RS = range(6)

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


def mix(rows, matrix):
    return [tuple(sum(x * g[o] for x, g in zip(row, matrix)) for o in range(len(matrix[0]))) for row in rows]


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
            pcm = target.read_bytes() if target.exists() and result.returncode == 0 else None
            return result, pcm

    def decode(self, data, *options):
        result, pcm = self.run_tool(data, *options)
        self.assertEqual(result.returncode, 0, result.stderr)
        return json.loads(result.stdout), pcm

    def reject(self, data, message, *options, code=1):
        result, _ = self.run_tool(data, *options)
        self.assertEqual(result.returncode, code, result.stdout)
        self.assertIn(message, result.stderr.decode())

    def check(self, data, matrix, sources, rows, *options, downmix_id=9):
        info, pcm = self.decode(data, '--downmix-layout', '2', *options)
        fields = dict(profile='mpegh_bed_fd', channels=2, cicp_layout=2, cicp_speakers=[0, 1],
                      speakers=['L', 'R'], downmix_id=downmix_id, downmix_source_speakers=list(sources),
                      frames=len(rows))
        self.assertEqual({k: info[k] for k in fields}, fields)
        for got, want in zip(info['downmix_matrix'], matrix):
            for g, w in zip(got, want):
                self.assertAlmostEqual(g, w, delta=2e-7 * max(1, w))
        output = list(struct.iter_unpack('<2f', pcm))
        self.assertEqual(len(output), len(rows))
        for n, (got, want) in enumerate(zip(output, mix(rows, matrix))):
            for o in range(2):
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
        # The first target uses rules. Only the second has a stereo matrix.
        bits = dmx.matrix(FIVE_ONE, ASYMMETRIC, **ASYMMETRIC_CODING)
        matrix = dmx.linear(ASYMMETRIC, FIVE_ONE)
        targets = [(4, 0, 1, []), (12, 1, 2, [([0], bits)])]
        extension = dmx.extensions((1, dmx.downmix_config(targets)))
        for codec in (b'mhm1', b'mha1'):
            samples, ticks, boxes, rows = track(6, codec == b'mha1', extensions=extension)
            # mhm1 trims the AUs, mha1 supplies overlap via AudioPreRoll.
            # Revisit the second AU after a cut across the AU boundary.
            edge = ticks[0]
            repeat = rows[edge+13:edge+60]
            edited = repeat + [(0.,) * 6] * 7 + rows[edge-23:edge+8] + repeat
            for start in (None, 2**40 + 3):
                with self.subTest(codec=codec, start=start):
                    t = (start or 0) + edge
                    edits = [(47, t + 13), (7, -1), (31, t - 23), (47, t + 13)]
                    data, _ = wrap(*samples, codec=codec, boxes=boxes, ticks=ticks, start=start,
                                   sync=[True, False], edits=edits, edit_version=int(start is not None))
                    self.check(data, matrix, FIVE_ONE, rows, *TRACK, downmix_id=12)
                    self.check(data, matrix, FIVE_ONE, edited, *MOVIE, downmix_id=12)

    def test_without_selection(self):
        # The instructions do not change the decoded bed unless a target is chosen.
        data = downmix_stream(dmx.matrix(FIVE_ONE, FOLD))
        info, pcm = self.decode(data)
        self.assertEqual((info['channels'], info['cicp_layout']), (6, 6))
        self.assertNotIn('downmix_id', info)
        self.assertEqual(pcm, self.decode(bed())[1])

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
            (downmix_stream(dmx.matrix(FIVE_ONE, FOLD, equalizer=True)), 'downmix equalizer', {}),
            (downmix_stream(dmx.matrix(FIVE_ONE, FOLD, template=True)), 'downmix compact template', {}),
            (downmix_stream(bits + '0'), 'invalid MPEG-H downmix matrix length', {}),
            (downmix_stream(bits[:-1]), 'truncated MPEG-H downmix', {}),
        ]
        for data, message, _ in cases:
            with self.subTest(message=message):
                self.reject(data, message, '--downmix-layout', '2')

        # A 7.1 bed has a well-defined layout, but not the supported pair.
        seven = mhas(config(12, extensions=dmx.extensions((1, dmx.downmix_config([(9, 1, 2, [([0], bits)])])))),
                     frames(12))
        self.reject(seven, 'downmix layout pair', '--downmix-layout', '2')
        # A matrix for a group that does not exist is invalid in any mode.
        bad = downmix_stream(bits, targets=[(9, 1, 2, [([1], bits)])])
        self.reject(bad, 'invalid MPEG-H downmix signal group')
        # Only stereo is a supported target, and only for mpegh-fd.
        self.reject(downmix_stream(bits), 'downmix target layout 2', '--downmix-layout', '6', code=2)


if __name__ == '__main__':
    TOOL = sys.argv.pop(1)
    unittest.main()
