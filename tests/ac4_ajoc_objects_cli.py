# SPDX-License-Identifier: Apache-2.0
"""Dry A-JOC upmix from independently authored ASF, matrix and OAMD words."""
from array import array
from pathlib import Path
import re
import struct
import sys
import unittest

from ac4_ajoc_cli import AjocFile, core_element, dry_matrix, frame, mp4, program, surround
from ac4_ajoc_wet_cli import alignment
from ac4_mp4 import bits
from ac4_rate_cli import LENGTHS, TICKS, filtered_at


def qmf_uniform(signal, gain, n=2048):
    # Part 1 §§5.7.3–4. For a frequency-independent row the real
    # modulation product is a cosine sum over all 64 subbands. It
    # vanishes unless the two phase indices sum to 128 (+1) or 0 (−1).
    # Place each slot's ten taps directly on the absolute PCM timeline.
    start, trim = alignment(n)
    frames = len(signal) - n
    output = [0.] * frames
    for slot in range((frames + trim + 63)//64):
        last = start + slot*64 + 63
        u = [sum(QWIN[i]*signal[last-i] for i in range(j, 640, 128) if 0 <= last-i < len(signal))
             for j in range(128)]
        u[0] = -u[0]
        level = gain(slot)
        for tap, window in enumerate(QWIN):
            index = slot*64 + tap - trim
            if 0 <= index < frames:
                output[index] += level * window * u[-tap % 128]
    return output


def basis(channel, spectra, n=2048):
    # A final silent transform closes the previous right half-window.
    blocks = [(n, [(k, v) for k, v in enumerate(row[channel], 1) if v]) for row in spectra]
    return array('f', surround.switching.reference(blocks + [(n, [])], full=n))


class DryObjects(AjocFile):
    kind = 'ac4-ajoc-objects'

    def test_wide_isf_dry_rows(self):
        from fixtures.ac4_wide import full
        raw = b''.join(full(i) for i in range(3))
        self.run_file(raw, reject=True)
        report, data = self.run_file(raw, '--assignment', 'declared')
        self.assertEqual((report['channels'], report['frames'], report['wide_objects']), (30, 6144, True))
        pcm = struct.unpack('<184320f', data)
        # Five independent IMDCT and QMF references. Six successive
        # groups of rows select the same inputs with increasing gains.
        for ch in range(5):
            ref = qmf_uniform(basis(ch, [surround.SPECTRA[0]]*3), lambda t: 205/1024)
            for group in range(6):
                actual = pcm[5*group+ch::30]
                error = max(abs(x - y*(group+1)) for x, y in zip(actual, ref))
                self.assertLess(error, 4e-9, (group, ch))

    def test_signal_order_and_boundaries(self):
        packets = program(3)
        raw = b''.join(packets)
        report, data = self.run_file(raw)
        self.assertEqual((report['profile'], report['stage']), ('ac4_ajoc_dry_objects', 'ajoc_dry_qmf'))
        self.assertEqual((report['channels'], report['objects'], report['ajoc_downmix_count'],
                          report['object_count'], report['frames']), (6, 6, 5, 6, 10240))
        self.assertNotIn('speakers', report)
        actual = struct.unpack('<61440f', data)
        reference = [qmf_uniform(basis(i, surround.SPECTRA), lambda t: 1025/1024) for i in range(5)]
        reference.append([left-right for left, right in zip(reference[0], reference[1])])
        for ch, plane in enumerate(reference):
            error = max(abs(x-y) for x, y in zip(actual[ch::6], plane))
            self.assertLess(error, 4e-9, f'object {ch}')
        self.assertEqual(self.run_file(raw*2)[1], data*2)
        self.assertEqual(self.run_file(raw, '--preroll', '2')[1], data[2*2048*6*4:])
        self.check_movie(packets, 3, 6, (report, data))

    def test_trailing_empty_edit(self):
        # Take a cut spanning the last QMF delivery boundary, then
        # append three complete 17-signal PCM frames of silence.
        packets = program(3, objects=17, compat=3)
        _, pcm = self.run_file(b''.join(packets))
        data = mp4(packets, objects=17, compat=3, edits=[(57, 8180), (3, -1)])
        report, audio = self.run_file(data, '--coded-stream', '1', '--timeline', 'movie')
        self.assertEqual((report['channels'], report['frames'], report['empty_edit_frames']), (17, 60, 3))
        stride = 17 * 4
        self.assertEqual(audio, pcm[8180*stride:8237*stride] + bytes(3 * stride))

    def test_ramp_across_aus(self):
        # A 64-slot ramp starts at slot 25. No new points are sent
        # in the following two AUs, spanning sequence-counter wrap.
        matrix = dry_matrix(1)
        matrix[3] = (25*64 + 63, 11)
        hold = [(0, 3), (1, 1), (0, 3)]
        first = frame(3, 1019, objects=1, matrix=matrix, rate=44100)
        rest = b''.join(frame(3, seq, objects=1, matrix=hold, independent=False, rate=44100)
                        for seq in (1020, 1))
        report, data = self.run_file(first + rest)
        self.assertEqual((report['sample_rate'], report['frames']), (44100, 6144))
        signal = basis(0, [surround.SPECTRA[0]] * 3)
        expected = qmf_uniform(signal, lambda t: min(1, max(0, (t-24)/64))*1025/1024)
        self.assertLess(max(abs(x-y) for x, y in zip(struct.unpack('<6144f', data), expected)), 4e-9)
        self.run_file(first + frame(3, 0, objects=1, matrix=hold, rate=44100), reject=True)

    def test_last_slot_and_long_ramp(self):
        # A 64-slot ramp can span 12 AUs. Probe both sides of every
        # boundary, including 1020 -> 1 and the final overlap.
        count = 14
        hold = [(0, 3), (1, 1), (0, 3)]
        for index, (n, ticks) in enumerate(zip(LENGTHS, TICKS)):
            with self.subTest(index=index):
                start = n//64 - 1
                matrix = dry_matrix(1)
                matrix[3] = (start*64 + 63, 11)
                raw = b''.join(frame(3, (1018+i)%1020 + 1, objects=1, index=index, independent=i == 0,
                                     matrix=hold if i else matrix) for i in range(count))
                report, data = self.run_file(raw)
                self.assertEqual(report['stage'], 'resampled_ajoc_dry_qmf')
                boundaries = [(i+4)*ticks//5 - 4*ticks//5 for i in range(count+1)]
                samples = struct.unpack(f'<{boundaries[-1]}f', data)
                signal = basis(0, [surround.SPECTRA[0]]*count, n)
                reference = array('f', qmf_uniform(signal, lambda t: min(1, max(0, (t+1-start)/64))*1025/1024, n))
                hz = 48000*5*n/ticks
                for edge in boundaries:
                    for m in range(max(edge-3, 0), min(edge+4, len(samples))):
                        t = (4*ticks//5+m)*5*n/ticks - 4*n
                        self.assertAlmostEqual(samples[m], filtered_at(reference, t, hz), delta=4e-9)
                if start < 31:
                    matrix[3] = ((start+1)*64, 11)
                    self.run_file(frame(3, 0, objects=1, index=index, matrix=matrix), reject=True)

    def test_dialogue_and_oamd_do_not_apply_gain(self):
        # Table 82: every prefix length, followed by a repeated
        # configuration with new coefficients, then coefficient reuse.
        coefficients = [(0, 1), (0b11101, 5), (15, 4), (16, 5), (0, 1)]
        config = [(1, 1), (0, 1), (2, 2), (1, 6)] + coefficients
        packets = [frame(3, 0, dialogue=config),
                   frame(3, 1, independent=False, dialogue=[(0, 2)] + coefficients),
                   frame(3, 2, independent=False, dialogue=[(1, 2)])]
        _, neutral = self.run_file(b''.join(frame(3, i) for i in range(3)))
        self.assertEqual(self.run_file(b''.join(packets))[1], neutral)
        # All dynamic objects marked inactive for rendering. The PCM
        # export precedes object gain and therefore preserves all rows.
        inactive = [(1, 1), (0, 1), (1, 3), (0, 8)] + [(2, 2)]*6
        self.assertEqual(self.run_file(frame(3, 0, update_fields=inactive))[1], self.run_file(frame(3, 0))[1])

    def test_dimensions_and_rejections(self):
        for count, compat in ((15, 1), (16, 3), (17, 7)):
            report, data = self.run_file(frame(3, 0, objects=count, compat=compat))
            self.assertEqual(report['objects'], count)
            pcm = struct.unpack(f'<{count*2048}f', data)
            for i in range(count):
                self.assertGreater(max(map(abs, pcm[i::count])), 1e-6)
        bed = [(0, 2), (1, 1), (2, 3)]
        short = bits(core_element(3, 0, 13) + dry_matrix(6)[:-3])
        no_blocks = [(1, 1), (0, 4)]

        def headphone(mode):
            return frame(3, 0, common=[(1, 1), (0, 1), (1, 1), (0, 1), (0x20 | (mode << 2), 8)])

        self.assertEqual(self.run_file(headphone(3))[1], self.run_file(frame(3, 0))[1])
        for packet in (frame(4, 0), frame(3, 0, adaptive=True),
                       frame(3, 0, objects=18, compat=7), frame(3, 0, assignment=bed),
                       frame(3, 0, audio=short), frame(3, 0, matrix=[(1, 3)]),
                       frame(3, 0, update_fields=no_blocks), headphone(4),  # Reserved mode.
                       frame(3, 0, update_fields=[(0, 2)]), frame(3, 0) + frame(3, 1, objects=5)):
            self.run_file(packet, reject=True)


if __name__ == '__main__':
    AjocFile.tool = sys.argv[1]
    window = Path(sys.argv[2]).read_text(encoding='utf-8').split('qwin[640]', 1)[1]
    QWIN = array('f', map(float, re.findall(r'float\(([^)]+)\)', window)))
    unittest.main(argv=sys.argv[:1])
