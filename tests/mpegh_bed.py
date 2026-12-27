# SPDX-License-Identifier: Apache-2.0
"""Compare MPEG-H channel beds and sample edits against direct cosine synthesis."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

from coded_mp4_fixture import box
from fixtures import mpegh_downmix as dmx, mpegh_explicit as explicit
from fixtures import mpegh_mae, mpegh_separate
from fixtures.mpegh_bed import LAYOUTS, audio_bits, compare, config, frames, reference
from fixtures.mpegh_fd import N, align, bits
from mpegh_fd_cli import MIX, MOVIE, TRACK, roll_extension
from mpegh_mp4 import EARCON_CONFIG, EARCON_INFO, EARCON_LAST, SYNC, TRIM, earcon_pcm, packet, wrap


def mono_cue(samples, code=None):
    # One centre PCM signal, ID 0, 48 kHz, Q15, loudness code 93.
    info = packet(19, bytes.fromhex('0100b010'), 2049)
    gain = '00' if code is None else f'01{code:08b}'
    cfg = packet(20, align('00000000' '00011' '000' '110' '0000000' '01011101' + gain), 2049)
    data = f'{0:014b}{len(samples):016b}' + ''.join(f'{s & 65535:016b}' for s in samples)
    return info + cfg + EARCON_LAST + packet(21, align(data), 2049)


def mhas(cfg, *aus):
    return SYNC + packet(1, cfg) + b''.join(packet(2, au) for au in aus)


def track(cicp, bare, *, extensions=''):
    if cicp == 13:
        source = explicit.CICP_13
        cfg = explicit.config(source, preset=13, level=14, preroll=bare, extensions=extensions)
        first, second = (explicit.audio_bits(source, n) for n in (0, 1))
        expected = explicit.reference(source, preroll=bare)
    else:
        cfg = config(cicp, preroll=bare, extensions=extensions)
        first, second = (audio_bits(cicp, n) for n in (0, 1))
        expected = reference(cicp, preroll=bare)
    if bare:
        # The hidden AU supplies a full overlap on each channel. mhaC
        # supplies the configuration, so the embedded copy can be omitted.
        mhac = box(b'mhaC', bytes([1, cfg[0], cicp, 0, len(cfg)]) + cfg)
        roll = roll_extension(prior=align('10' + first))
        samples = [align('1' + roll + first), align('00' + second)]
        return samples, [N, N], mhac, expected
    samples = [SYNC + packet(1, cfg) + TRIM + packet(2, align('1' + first)),
               packet(17, b'\x80\x4f') + packet(2, align('0' + second))]
    return samples, [N - 96, N - 79], b'', expected[96:-79]


class ChannelBeds(unittest.TestCase):
    def decode(self, data, *options, reject=False, mode='mpegh-fd'):
        with tempfile.TemporaryDirectory() as tmp:
            source, target = Path(tmp) / 'input', Path(tmp) / 'output.f32le'
            source.write_bytes(data)
            result = subprocess.run([TOOL, 'decode', mode, source, target, *options],
                                    capture_output=True)
            self.assertEqual(result.returncode, int(reject), result.stderr)
            if reject:
                self.assertFalse(target.exists())
                self.assertFalse(result.stdout)
                return
            return json.loads(result.stdout), target.read_bytes()

    def check(self, cicp, data, expected, *options, embedded=0, units=2):
        info, pcm = self.decode(data, *options)
        speakers = explicit.SPEAKERS_13 if cicp == 13 else LAYOUTS[cicp]
        fields = dict(profile='mpegh_stereo_fd' if cicp == 2 else 'mpegh_bed_fd',
                      sample_rate=48000, channels=len(speakers), cicp_layout=cicp,
                      speakers=list(speakers), frames=len(expected), access_units=units,
                      dependent_access_units=1, embedded_preroll_units=embedded)
        self.assertEqual({k: info[k] for k in fields}, fields)
        if cicp == 13:
            self.assertEqual(info['cicp_speakers'], list(explicit.CICP_13))
        compare(cicp, pcm, expected, speakers=speakers)
        return info

    def test_mhas_beds(self):
        for cicp in LAYOUTS:
            with self.subTest(cicp=cicp):
                self.check(cicp, mhas(config(cicp), *frames(cicp)), reference(cicp))

    def test_discrete_channel_groups(self):
        # L/R inherits the reference layout. The centre has its own one,
        # and can precede or follow the stereo group.
        dry = reference(3)
        for layouts, elements, ids in (((2, 1), 'PS', (0, 1, 2)), ((1, 2), 'SP', (2, 0, 1))):
            cfg = dmx.grouped_config(layouts)
            units = frames(3, sequence=elements, frequencies=tuple(4+i for i in ids))
            report, pcm = self.decode(mhas(cfg, *units))
            names = [LAYOUTS[3][i] for i in ids]
            self.assertEqual((report['profile'], report['cicp_layout'], report['cicp_speakers'], report['speakers']),
                             ('mpegh_bed_fd', 0, list(ids), names))
            compare(0, pcm, [tuple(row[i] for i in ids) for row in dry], speakers=names)
        # A CPE may not join C and L across the group boundary.
        crossed = dmx.grouped_config((1, 2), sequence='PS')
        self.decode(mhas(crossed, *frames(3)), reject=True)

    def test_earcon_mix_uses_output_speakers(self):
        # A single C cue with constant programme attenuation, then an
        # unrelated L/R sequence. The bed keeps its own overlap throughout.
        mono = mono_cue((16384, -32768, 32767), 80)
        stereo = EARCON_INFO + EARCON_CONFIG + EARCON_LAST + earcon_pcm(11, 0, '1000c000')
        for ids in ((2,), (1, 2), (1, 0), (4, 3, 2, 1, 5, 0), explicit.CICP_13):
            with self.subTest(speakers=ids):
                units = (packet(1, explicit.config(ids, level=14)) + mono + packet(2, explicit.au(ids, 0)),
                         stereo + packet(2, explicit.au(ids, 1)))
                info, mixed = self.decode(b''.join(units), *MIX)
                self.assertEqual((info['earcon_packets'], info['earcon_sequences']), (2, 2))
                expected = []
                for n, row in enumerate(explicit.reference(ids)):
                    gain = 0.1 + 0.9 * abs(N - n) / N
                    result = [v * gain for v in row]
                    if n < 3:
                        x = (0.5, -1, 32767/32768)[n]
                        if 2 in ids:
                            result[ids.index(2)] += x
                        else:
                            for i in (0, 1):
                                result[ids.index(i)] += x / 2**0.5
                    if N <= n < N + 11:
                        if 0 not in ids:
                            result[ids.index(2)] += (0.125 - 0.5) / 2
                        else:
                            result[ids.index(0)] += 0.125
                            result[ids.index(1)] -= 0.5
                    expected.append(result)
                compare(0, mixed, expected, speakers=ids)
                file = wrap(*units, sync=[True, False], start=307, edits=[])[0]
                self.assertEqual(self.decode(file, *MOVIE, *MIX)[1], mixed)

        # A pair of surround channels has no supported cue destination.
        ids = (4, 5)
        audio = packet(2, explicit.au(ids, 0))
        config_packet = packet(1, explicit.config(ids))
        dry = self.decode(config_packet + audio)[1]
        self.assertEqual(self.decode(config_packet + audio, *MIX)[1], dry)
        self.decode(config_packet + mono + audio, *MIX, reject=True)

    def test_earcon_mix_after_mae_and_passive_downmix(self):
        # The cue enters after MAE and downmix. A muted programme and
        # a matrix that drops the centre input both retain the cue.
        cue = mono_cue((12000, -6000))
        matrix = dmx.matrix(tuple(range(6)), {(0, 0): 0, (1, 1): 0})
        downmix = dmx.downmix_config([(4, 1, 2, [([0], matrix)])])
        ext = dmx.extensions((1, downmix))
        combined = dmx.extensions((1, downmix), (3, bits(mpegh_mae.SURROUND)))
        for mode, options, cfg, audio, bed, gain in (
                ('mpegh-mae', (), mpegh_mae.embedded(), frames(2, sequence='P')[0], 2, 10**0.3),
                ('mpegh-fd', ('--mae', '9'), mpegh_mae.embedded(), frames(2, sequence='P')[0], 2, 0),
                ('mpegh-mae', ('--downmix-layout', '2'), config(6, extensions=combined), frames(6)[0], 6, 10**0.3),
                ('mpegh-fd', ('--downmix-layout', '2'), config(6, extensions=ext), frames(6)[0], 6, 1)):
            data = packet(1, cfg) + cue + packet(2, audio)
            _, mixed = self.decode(data, *options, *MIX, mode=mode)
            expected = [[x * gain for x in row[:2]] for row in reference(bed)[:N]]
            for i, x in enumerate((12000, -6000)):
                for channel in range(2):
                    expected[i][channel] += x / (32768 * 2**0.5)
            compare(2, mixed, expected)

    def test_direct_22_2(self):
        source = explicit.CICP_13
        cfg = explicit.config(source, preset=13, level=14)
        first, second = (explicit.au(source, i) for i in (0, 1))
        data = mhas(cfg, first, second)
        self.check(13, data, explicit.reference(source))
        # Both Level 4 profiles cover a 24-channel bed. The Baseline
        # Level 3 exception at this size is restricted to object SCEs.
        self.check(13, mhas(explicit.config(source, preset=13, level=0x13), first, second),
                   explicit.reference(source))
        self.decode(mhas(explicit.config(source, preset=13, level=0x12), first), reject=True)
        # MAE has a complete signal group. Neither ignoring the scene
        # nor opting into an interactive 24-channel bed is supported.
        scene = mpegh_mae.scene([mpegh_mae.group(1, range(24), contiguous=True)], maximum=23)
        interactive = mhas(cfg) + packet(3, scene) + packet(2, first)
        self.decode(interactive, reject=True)
        self.decode(interactive, mode='mpegh-mae', reject=True)
        self.decode(data, mode='mpegh-oam', reject=True)
        # A dedicated LFE element cannot move from LFE3 to the lower
        # right full-band slot even though they share the same direction.
        swapped = list(source)
        swapped[9], swapped[23] = swapped[23], swapped[9]
        wrong = explicit.config(swapped, preset=13, level=14)
        self.decode(mhas(wrong, explicit.au(swapped, 0)), reject=True)
        self.decode(mhas(explicit.config(source, preset=13, level=13), first), reject=True)
        self.decode(mhas(cfg, first, second[:-1]), reject=True)

    def test_explicit_22_2(self):
        # Three right-first mirrored pairs. LFE3 and Bfr share a direction,
        # as do LFE2 and Bfl. Each signal has its own nonzero level.
        pairs = (36, 26, 28, 27, 33, 32)
        source = pairs + tuple(i for i in explicit.CICP_13 if i not in pairs)
        tail = [(i, False) for i in source[len(pairs):]]
        layout = explicit.flexible((36, True), (28, True), (33, True), *tail)
        labels = dict(zip(explicit.CICP_13, explicit.SPEAKERS_13))
        names = [labels[i] for i in source]
        aus = [explicit.au(source, i) for i in range(2)]
        rows = explicit.reference(source)
        for options in ({}, dict(layout=layout), dict(group=layout)):
            with self.subTest(placement=list(options)):
                cfg = explicit.config(source, level=14, **options)
                report, pcm = self.decode(mhas(cfg, *aus))
                self.assertEqual((report['cicp_layout'], report['cicp_speakers'], report['speakers']),
                                 (0, list(source), names))
                compare(0, pcm, rows, speakers=names)

        # The group must agree in order. An angular LFE or a 30° top-front
        # pair in place of the 45° indices loses the exact indexed set.
        wrong_lfe = explicit.flexible(((-45, -15, True), True), (28, True), (33, True), *tail)
        for options in (dict(group=f'00{13:06b}'), dict(layout=wrong_lfe)):
            self.decode(mhas(explicit.config(source, level=14, **options), *aus), reject=True)
        other = source[:4] + (18, 17) + source[6:]
        self.decode(mhas(explicit.config(other, level=14), *aus), reject=True)

    def test_explicit_speaker_order(self):
        for preset, (indices, names) in explicit.PRESETS.items():
            with self.subTest(preset=preset):
                aus = [explicit.au(indices, i) for i in range(2)]
                report, pcm = self.decode(mhas(explicit.config(indices, preset=preset), *aus))
                self.assertEqual((report['cicp_layout'], report['cicp_speakers'], report['speakers']),
                                 (preset, list(indices), list(names)))
                compare(preset, pcm, explicit.reference(indices), speakers=names)
                # The matching explicit list must produce exactly the same signals.
                self.assertEqual(self.decode(mhas(explicit.config(indices), *aus))[1], pcm)

        indices = explicit.INDICES[::-1]
        report, pcm = self.decode(mhas(explicit.config(indices), *(explicit.au(indices, i) for i in range(2))))
        self.assertEqual((report['cicp_layout'], report['cicp_speakers'], report['speakers']),
                         (0, list(indices), list(explicit.SPEAKERS[::-1])))
        compare(0, pcm, explicit.reference(), speakers=explicit.SPEAKERS[::-1])
        # Repeated index, distinct indices with one role, unsupported speaker,
        # and an explicit 17th signal over the LC level 3 limit.
        for ids in ((0, 0), (20, 30), (0, 26), (*indices, 10)):
            with self.subTest(ids=ids):
                self.decode(mhas(explicit.config(ids), explicit.au(ids, 0)), reject=True)

    def test_flexible_speaker_order(self):
        # Right-first mirror pairs and median positions mix CICP and angular
        # descriptions. The 1° version uses explicit elevations for the heights.
        indices = (1, 0, 2, 3, 42, 41, 10, 19, 22, 25, 31, 30, 23, 24)
        labels = ('R', 'L', 'C', 'LFE', 'Rb', 'Lb', 'BC', 'Tfc', 'Tbc', 'TC', 'Tbr', 'Tbl', 'Tsl', 'Tsr')
        aus = [explicit.au(indices, i) for i in range(2)]
        expected = explicit.reference(indices)
        peak = samples = 0
        for precise in (False, True):
            layout = explicit.flexible((1, True), ((0, 0), False), (3, False), ((-150, 0), True),
                                       ((180, 0), False), (19, False), ((180, 35), False), ((0, 90), False),
                                       ((-110, 35), True), (23, True), precise=precise)
            for cfg in (explicit.config(indices, layout=layout), explicit.config(indices, group=layout)):
                report, pcm = self.decode(mhas(cfg, *aus))
                self.assertEqual((report['cicp_layout'], report['cicp_speakers'], report['speakers']),
                                 (0, list(indices), list(labels)))
                peak = max(peak, *compare(0, pcm, expected, speakers=labels))
                samples += len(pcm) // 4
        print(f'Flexible bed: {samples} samples, max absolute error {peak:.9g}')

    def test_flexible_layout_requires_exact_identity(self):
        # Off-grid coordinates, an unrepresentable LFE and screen-relative
        # identities cannot be relabelled as ordinary front channels.
        for speaker in ((31, 0), (30, 34), (30, 0, True), 39):
            with self.subTest(speaker=speaker):
                layout = explicit.flexible((speaker, True), precise=True)
                self.decode(mhas(explicit.config((0, 1), layout=layout), explicit.au((0, 1), 0)), reject=True)
        # Two different rear-height pairs have the same role names. An
        # override of the reference bed still has to match the exact IDs.
        group = explicit.flexible(((135, 35), True))
        wrong = explicit.config((30, 31), group=group)
        self.decode(mhas(wrong, explicit.au((30, 31), 0)), reject=True)
        repeated = explicit.flexible((20, True), ((110, 35), True))
        ids = (20, 21, 30, 31)
        self.decode(mhas(explicit.config(ids, layout=repeated), explicit.au(ids, 0)), reject=True)

    def test_lfe_and_shifted_pairs(self):
        # ISO/IEC 23008-9 Table 16 includes both C6 and C100 (six SCEs).
        expected = reference(6)
        sequence = 'S' * 6
        self.check(6, mhas(config(6, sequence=sequence), *frames(6, sequence=sequence)), expected)

        # The pairs are L/Ls and R/Rs. The second pair skips two free
        # slots after R (C and LFE), with Ls already occupied.
        cfg = config(6, sequence='PPSF', shifts=(2, 1))
        aus = frames(6, sequence='PPSF', frequencies=(4, 8, 5, 9, 6, 1))
        self.check(6, mhas(cfg, *aus), expected)

        # The LFE and all five other tails survive a fully hidden AU.
        stream = SYNC + packet(1, cfg) + packet(17, b'\xa4\x00') + b''.join(packet(2, a) for a in aus)
        self.check(6, stream, expected[N:], units=1)

    def test_single_channel_transitions(self):
        # Only C transitions through LONG_START, eight KBD short windows
        # and LONG_STOP. Its short and stop payloads both include TNS.
        # The two pairs and LFE hold their long windows over all three AUs.
        aus = []
        for i, au in ((7, 0), (8, 0), (9, 1)):
            _, right, end, _ = mpegh_separate.BOUNDARIES[i]
            centre = ('00' if i == 7 else '01') + bits(mpegh_separate.FRAMES[i])[right:end]
            front = audio_bits(6, au, sequence='P')
            rest = audio_bits(6, au, sequence='FP', frequencies=(1, 8, 9))
            aus.append(align(str(1 - au) + front + centre + rest))
        bed = reference(6)[:N] + reference(6, preroll=True)
        centre_pcm = mpegh_separate.reference(range(7, 10))
        expected = [row[:2] + (c,) + row[3:] for row, (_, c) in zip(bed, centre_pcm)]
        self.check(6, mhas(config(6), *aus), expected, units=3)

        # LONG_START has the same field widths as ONLY_LONG. A dedicated
        # LFE must reject it even with no subsequent window to join.
        raw = bits(frames(6)[0])
        pos = 1 + len(audio_bits(6, 0, sequence='PS')) + 8
        self.decode(mhas(config(6), align(raw[:pos] + '01' + raw[pos+2:])), reject=True)

    def test_mp4_and_fragmented_edits(self):
        for cicp in (6, 13, 19):
            for codec in (b'mhm1', b'mha1'):
                bare = codec == b'mha1'
                samples, ticks, boxes, expected = track(cicp, bare)
                edge = ticks[0]
                zeros = (0.,) * len(expected[0])
                repeat = expected[edge+10:edge+118]
                edited = [zeros] * 11 + repeat + expected[edge-31:edge+67] + repeat + [zeros] * 16
                for start in (None, 2**45 + 5):
                    with self.subTest(cicp=cicp, codec=codec, start=start):
                        t = (start or 0) + edge
                        cuts = [(11, -1), (108, t + 10), (98, t - 31), (108, t + 10), (16, -1)]
                        data, _ = wrap(*samples, codec=codec, boxes=boxes, ticks=ticks,
                                       start=start, sync=[True, False], edits=cuts,
                                       edit_version=int(start is not None))
                        self.check(cicp, data, expected, *TRACK, embedded=int(bare))
                        report = self.check(cicp, data, edited, *MOVIE, embedded=int(bare))
                        self.assertEqual((report['decoded_access_units'], report['empty_edit_frames']), (2, 27))

    def test_layout_and_element_limits(self):
        for cicp, level in ((6, 11), (16, 12)):
            with self.subTest(cicp=cicp, level=level):
                self.decode(mhas(bytes([level]) + config(cicp)[1:], *frames(cicp)), reject=True)
        # Dedicated LFE routed to BC, then a CPE routed to C/LFE.
        for cicp, sequence, frequencies in [(4, 'PSF', (4, 5, 6, 1)), (6, 'PPP', (4, 5, 6, 7, 8, 9))]:
            with self.subTest(cicp=cicp, sequence=sequence):
                cfg = config(cicp, sequence=sequence)
                aus = frames(cicp, sequence=sequence, frequencies=frequencies)
                self.decode(mhas(cfg, *aus), reject=True)

        # An unsupported tool on the first pair, followed by a plain pair.
        cfg = bits(config(6))
        self.decode(mhas(align(cfg[:47] + '1' + cfg[48:]), *frames(6)), reject=True)
        # Same channel count and element order, different speaker identities.
        self.decode(mhas(config(12), *frames(12)) + mhas(config(14), *frames(14)), reject=True)

    def test_late_failure_discards_pcm(self):
        cfg = config(19)
        first, second = frames(19)
        # The dependent entry needs every channel's arithmetic context.
        self.decode(mhas(cfg, second), reject=True)
        # Cut inside the LFE or final pair. Also test FAC on the very
        # last channel and an extra byte after the final alignment.
        bad_fac = align('0' + audio_bits(19, 1)[:-1] + '1')
        for bad in (second[:14], second[:-1], bad_fac, second + b'\0'):
            with self.subTest(size=len(bad)):
                self.decode(mhas(cfg, first, bad), reject=True)


if __name__ == '__main__':
    TOOL = sys.argv.pop(1)
    unittest.main()
