# SPDX-License-Identifier: Apache-2.0
"""Direct AC-4 object signals. ETSI TS 103 190-2 §§6.2.1–6.2.3."""
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

from ac4_mp4 import bits, dsi_v1, movie
import ac4_rate_cli as rates
import ac4_surround_cli as surround
import ac4_switch_cli as switching


def audio_data(count, index):
    # §6.2.3.3. The object count selects the channel element's coding
    # syntax. Use M/S for the pair and the full matrix for larger tuples.
    if count >= 3:
        return surround.coded_audio(2, 1, index) if count == 3 else surround.coded_audio(3, 3, index)
    n = 2048 if index == 13 else rates.LENGTHS[index]
    transform = (1, 1) if n >= 1536 else (3 if n >= 768 else 2, 2)
    section = [(1, 4), (0, 5 if n >= 768 else 3)]
    header = [(0, 2), transform, (1, 6)]
    if count == 2:
        header = [(0, 2), (1, 1), transform, (1, 6), (2, 2)]
    words = section + [(0b01110, 5), (112, 8), (0, 1)]  # X[1] = 8
    if count == 2:
        words += section + [(0b01010, 5), (108, 8), (0, 1)]  # X[2] = -4
    return bits(header + words)


def oamd_data(count, independent):
    # §§6.2.2.4, 6.2.8. Separate OAMD substream, one update per object.
    fields = [(1, 1), (1, 1), (0, 2), (1, 1), (0, 1), (1, 3), (0, 8)]
    for i in range(count):
        if independent:
            fields += [(0, 1), (1, 1), (7*i, 6), (31, 6), (0, 5), (3, 2), (0, 1)]
        else:
            fields += [(0b0110, 4)]  # Active, reuse basic and render properties.
    return bits(fields)


def frame(count, seq, *, index=13, independent=True, dialnorm=96, rate=48000,
          audio=None, metadata=None, presentation=None, compat=1, assignment=((1, 1), (0, 1)),
          alternative=False, oamd=None, oamd_independent=None, ajoc=False, pres_independent=None,
          presentation_id=None):
    # Three table entries. The presentation and OAMD occupy their own
    # byte ranges before the object audio and its tools metadata.
    if audio is None:
        audio = audio_data(count, index)
    if metadata is None:
        metadata = bits([(0, 4), (1, 7), (0, 3)])
    if presentation is None:
        presentation = bits([(0, 1), (dialnorm, 7), (0, 1), (1, 5), (0, 4)])
    if oamd_independent is None:
        oamd_independent = independent
    if pres_independent is None:
        pres_independent = independent
    payloads = [presentation, oamd_data(count, oamd_independent) if oamd is None else oamd,
                struct.pack('>H', len(audio) << 1) + audio + metadata]
    sync = (int(independent), 1)
    fs = int(rate == 48000)
    toc = [(2, 2), (seq, 10), (0, 1), (fs, 1), (index, 4), sync, (1, 1), (0, 2)]
    toc += [(1, 1), (2, 2), (compat, 3), (presentation_id is not None, 1)]
    if presentation_id is not None:
        toc += [(presentation_id, 2), (0, 1)]  # One group of variable_bits(2).
    if index <= 4 or 7 <= index <= 9:
        toc += [(0, 1)]
    if 5 <= index <= 12:
        toc += [(0, 1)]
    toc += [(0, 10), (0, 1), (0, 3), (0, 2), (int(alternative), 1), (int(pres_independent), 1), (0, 2)]
    toc += [(0b10101, 5), (int(oamd_independent), 1), (1, 2), (int(ajoc), 1)]
    if ajoc:
        toc += [(0b010, 3), (count - 1, 4), (1, 1)]  # Static 5.0 downmix.
    else:
        toc += [((0, 1, 2, 3, 5).index(count), 3)] + list(assignment)
    toc += [(0, fs + 1), sync, (2, 2), (0, 1)]
    raw = bits(toc + [(3, 2)] + [(len(p), 11) for p in payloads]) + b''.join(payloads)
    return b'\xac\x40' + struct.pack('>H', len(raw)) + raw


# Independent matrix results, columns indexed from spectral bin 1.
SPECTRA = {
    1: ((8,),),
    2: ((8, -4), (8, 4)),
    3: ((-8, -4, 19.2), (0, 4, 12.8), (8, -4, 19.2)),
    5: surround.SPECTRA[-1],
}


def check_pcm(test, count, index, pcm, units=1):
    n = 2048 if index == 13 else rates.LENGTHS[index]
    frames = units*n if index == 13 else units*rates.TICKS[index] // 5
    test.assertEqual(len(pcm), count * frames)
    for ch, spectrum in enumerate(SPECTRA[count]):
        signal = switching.reference([(n, list(enumerate(spectrum, 1)))] * units, full=n)
        if index == 13:
            for actual, expected in zip(pcm[ch::count], signal):
                test.assertAlmostEqual(actual, expected, delta=2e-8)
        else:
            ratio = 5*n / rates.TICKS[index]
            probes = set(range(0, frames, 37))
            for i in range(units + 1):
                edge = i*rates.TICKS[index] // 5
                probes.update(range(max(0, edge - 4), min(frames, edge + 4)))
            for i in probes:
                expected = rates.filtered_at(signal, i * ratio, 48000 * ratio)
                test.assertAlmostEqual(pcm[i*count+ch], expected, delta=5e-8)


def dual_bed_reference(decode, count, index):
    from fixtures.ac4_direct import dual_bed

    # Each single-LFE stream yields its low-frequency signal followed by
    # the same five full-band signals. Insert the second LFE after the first.
    first, second = (decode(b''.join(dual_bed(i, index=index, only_lfe=lane) for i in range(count)))[1]
                     for lane in (0, 1))
    return b''.join(first[p:p+4] + second[p:p+4] + first[p+4:p+24] for p in range(0, len(first), 24))


class DirectObjects(unittest.TestCase):
    def run_file(self, coded, *args, reject=False, kind='ac4-objects'):
        with tempfile.TemporaryDirectory() as tmp:
            source, target = Path(tmp) / 'input', Path(tmp) / 'pcm'
            source.write_bytes(coded)
            result = subprocess.run([TOOL, 'decode', kind, source, target, *args], capture_output=True)
            if reject:
                self.assertEqual(result.returncode, 1, result.stderr)
                self.assertFalse(target.exists())
                self.assertFalse(result.stdout)
                return
            self.assertEqual(result.returncode, 0, result.stderr)
            return json.loads(result.stdout), target.read_bytes()

    def test_independent_substream_flags(self):
        with tempfile.TemporaryDirectory() as tmp:
            source = Path(tmp) / "objects.ac4"
            source.write_bytes(frame(2, 0) + frame(2, 1, independent=False, pres_independent=True) +
                               frame(2, 2, independent=False, oamd_independent=True))
            entries = [json.loads(line) for line in subprocess.check_output(
                [TOOL, "inspect", "ac4-toc", source]).splitlines()]
        self.assertEqual([(r["programs"][0]["independent"], r["groups"][0]["oamd_independent"],
                           r["groups"][0]["audio"][0]["dynamic_objects"]) for r in entries],
                         [(True, True, True), (True, False, True), (False, True, True)])

    def test_object_signals(self):
        # Hold each tuple across a dependent frame and a fresh I-frame.
        # The sequence wraps normally at 1020. Only zero clears overlap.
        for count in SPECTRA:
            for rate in (44100, 48000):
                with self.subTest(count=count, rate=rate):
                    stream = b''.join(frame(count, i, independent=i != 1020, rate=rate)
                                      for i in (1019, 1020, 1))
                    report, data = self.run_file(stream)
                    self.assertEqual((report['profile'], report['objects'], report['channels']),
                                     ('ac4_direct_objects_asf', count, count))
                    self.assertFalse({'speaker', 'speakers'} & report.keys())
                    self.assertEqual((report['sample_rate'], report['frames']), (rate, 6144))
                    check_pcm(self, count, 13, struct.unpack(f'<{6144 * count}f', data), units=3)
        splice = frame(5, 0)
        self.assertEqual(self.run_file(splice * 2)[1], self.run_file(splice)[1] * 2)

    def test_shared_pair_with_separate_oamd(self):
        from fixtures.ac4_direct import DYNAMIC, assigned, shared_pair

        stream = b''.join(shared_pair())
        # The two presentations refer to the same audio. Compare both
        # selections with the whole, unfragmented elementary pair.
        reference = b''.join(assigned(i, (2,), (DYNAMIC,), index=3) for i in range(2))
        _, expected = self.run_file(reference)
        for identifier, slots in ((1, [dict(kind='bed', speaker=r) for r in ('L', 'R')]),
                                  (2, [dict(kind='dynamic', ordinal=i) for i in range(2)])):
            report, pcm = self.run_file(stream, '--presentation-id', str(identifier), '--assignment', 'declared')
            self.assertEqual((report['rate_fraction'], report['transmission_frames']), (2, 4))
            self.assertEqual(report['slot_ranges'], [dict(first_frame=0, frames=3203, slots=slots)])
            self.assertEqual(pcm, expected)

    def test_declared_mixed_signals_and_movie_edits(self):
        from ac4_direct_substreams_mp4 import group_dsi
        from fixtures.ac4_direct import DYNAMIC, DYNAMIC_LFE, assigned, bed_code

        def units(middle):
            return [assigned(i, (1, 2, 1), (DYNAMIC, middle, DYNAMIC_LFE), index=3, slots=(4, 2, 3))
                    for i in range(3)]

        declared = ('--assignment', 'declared')
        packets = units(bed_code(0))
        raw = b''.join(packets)
        self.run_file(raw, reject=True)
        report, pcm = self.run_file(raw, *declared)
        self.assertEqual(pcm, self.run_file(b''.join(units(DYNAMIC)))[1])
        slots = [dict(kind='bed', speaker='LFE'), dict(kind='dynamic', ordinal=0),
                 dict(kind='bed', speaker='L'), dict(kind='bed', speaker='R'), dict(kind='dynamic', ordinal=1)]
        self.assertEqual(report['slot_ranges'], [dict(first_frame=0, frames=4804, slots=slots)])

        # The DSI lists dynamic, bed, dynamic in declaration order.
        # Cut across a frame boundary, leave a gap, then repeat early samples.
        origin = 2**35
        for flags in ((4, 8, 4), (4, 2, 4), (4, 4, 8)):
            dsi = group_dsi(3, 1, [(0, None, flag) for flag in flags])
            encoded, _ = movie([p[4:] for p in packets], [8008]*3, start=origin, dsi=dsi,
                               edits=[(15, origin+8000), (7, -1), (20, origin+375)],
                               scale=240000, movie_scale=48000, edit_version=1, sync=[True, False, False])
            args = (*declared, '--coded-stream', '1', '--timeline', 'movie')
            if flags != (4, 8, 4):
                self.run_file(encoded, *args, reject=True)
                continue
            edited, output = self.run_file(encoded, *args)
            self.assertEqual(output, pcm[1600*20:1615*20] + bytes(7*20) + pcm[75*20:95*20])
            self.assertEqual(edited['slot_ranges'], [dict(first_frame=0, frames=15, slots=slots),
                                                    dict(first_frame=22, frames=20, slots=slots)])

    def test_distributed_bed_ranges_and_reverse_edits(self):
        from ac4_direct_substreams_mp4 import group_dsi
        from fixtures.ac4_adaptive import timing
        from fixtures.ac4_direct import assigned, bed_code, updates

        counts, roles = (2,), (bed_code(0),)
        slots = [dict(kind='bed', speaker=s) for s in ('L', 'R')]

        def packet(i, enabled):
            if i == 1:
                # Change only the common flag, with no per-object updates.
                metadata = bits([(1, 1), (1, 1), (int(enabled), 1), (0, 1)] + timing(0))
            else:
                metadata = updates(counts, roles, i == 0, distribute=enabled)
            return assigned(i, counts, roles, index=3, oamd=metadata)

        def span(first, frames, enabled):
            return dict(first_frame=first, frames=frames, slots=slots, distribute_bed_channels=enabled)

        packets = [packet(i, enabled) for i, enabled in enumerate((False, True, True, False))]
        raw = b''.join(packets)
        declared = ('--assignment', 'declared')
        distributed = ('--assignment', 'distributed')
        self.run_file(raw, *declared, reject=True)
        baseline = b''.join(packet(i, False) for i in range(4))
        _, expected = self.run_file(baseline, *declared)
        report, pcm = self.run_file(raw, *distributed)
        self.assertEqual(pcm, expected)
        self.assertEqual(report['slot_ranges'], [span(0, 1601, False), span(1601, 3203, True),
                                                span(4804, 1602, False)])

        # Write the last transition first. The earlier source samples join
        # its right edge. Silence separates two ranges with identical flags.
        origin = 2**35
        encoded, _ = movie([p[4:] for p in packets], [8008]*4, start=origin,
                           dsi=group_dsi(3, 1, [(0, None, 8)]), scale=240000, movie_scale=48000,
                           edits=[(8, origin+4802*5), (4, origin+24*5), (5, -1),
                                  (7, origin+1599*5), (6, origin+1608*5)],
                           edit_version=1, sync=[True, False, False, False])
        edited, audio = self.run_file(encoded, *distributed, '--coded-stream', '1', '--timeline', 'movie')
        self.assertEqual(audio, pcm[4802*8:4810*8] + pcm[24*8:28*8] + bytes(5*8) +
                         pcm[1599*8:1606*8] + pcm[1608*8:1614*8])
        self.assertEqual(edited['slot_ranges'], [span(0, 2, True), span(2, 10, False),
                                                span(17, 2, False), span(19, 11, True)])

    def test_declared_static_lfe_and_dsi(self):
        from ac4_direct_substreams_mp4 import group_dsi
        from fixtures.ac4_direct import DYNAMIC_LFE, assigned, bed_code, bed_mask

        dynamic = b''.join(assigned(i, (5,), (DYNAMIC_LFE,), index=3) for i in range(3))
        _, expected = self.run_file(dynamic)
        # The three equivalent declarations keep the LFE after C in
        # object metadata. The PCM export puts its signal at index zero.
        units = [assigned(i, (5,), (a,), index=3, bed_lfe_lane=0)
                 for i, a in enumerate((bed_code(2), bed_mask(15), bed_mask(63, standard=False)))]
        raw = b''.join(units)
        self.run_file(raw, reject=True)
        report, pcm = self.run_file(raw, '--assignment', 'declared')
        self.assertEqual(pcm, expected)
        slots = [dict(kind='bed', speaker=r) for r in ('LFE', 'L', 'R', 'C', 'Ls', 'Rs')]
        self.assertEqual(report['slot_ranges'], [dict(first_frame=0, frames=4804, slots=slots)])
        self.assertEqual(report['lfe_signal_index'], 0)
        self.assertNotIn('lfe2_signal_index', report)
        # Table E.15 identifies a bed. A static LFE does not add a dynamic object.
        for flags in (8, 12, 4):
            dsi = group_dsi(3, 1, [(0, None, flags)])
            data, _ = movie([u[4:] for u in units], [8008]*3, scale=240000, movie_scale=48000,
                            dsi=dsi, sync=[True, False, False])
            args = ('--coded-stream', '1', '--assignment', 'declared')
            if flags == 8:
                self.assertEqual(self.run_file(data, *args)[1], expected)
            else:
                self.run_file(data, *args, reject=True)

    def test_declared_dual_lfe_and_movie(self):
        from ac4_direct_substreams_mp4 import group_dsi
        from fixtures.ac4_direct import DYNAMIC_LFE, assigned, dual_bed

        # The second substream comes first on the wire. Equivalent group
        # and speaker masks alternate across the same continuous bed.
        packets = [dual_bed(i, index=3, standard=i != 1, slots=(3, 2)) for i in range(3)]
        raw = b''.join(packets)
        self.run_file(raw, reject=True)
        # A pair of dynamic b_lfe flags provides no LFE2 identity.
        ambiguous = assigned(0, (1, 1), (DYNAMIC_LFE, DYNAMIC_LFE))
        self.run_file(ambiguous, '--assignment', 'declared', reject=True)
        report, pcm = self.run_file(raw, '--assignment', 'declared')
        self.assertEqual((report['channels'], report['lfe_signal_index'], report['lfe2_signal_index']), (7, 0, 1))
        slots = [dict(kind='bed', speaker=r) for r in ('LFE', 'LFE2', 'L', 'R', 'C', 'Ls', 'Rs')]
        self.assertEqual(report['slot_ranges'], [dict(first_frame=0, frames=4804, slots=slots)])
        expected = dual_bed_reference(self.run_file, len(packets), 3)
        self.assertEqual(pcm, expected)

        # Each movie run crosses an AU boundary, with a gap between runs.
        origin = 2**35
        data, _ = movie([p[4:] for p in packets], [8008]*3, start=origin, scale=240000, movie_scale=48000,
                        edits=[(13, origin+3197*5), (7, -1), (33, origin+1597*5)], edit_version=1,
                        dsi=group_dsi(3, 1, [(0, None, 8)]*2), sync=[True, False, False])
        edited, output = self.run_file(data, '--assignment', 'declared', '--coded-stream', '1', '--timeline', 'movie')
        self.assertEqual(output, expected[3197*28:3210*28] + bytes(7*28) + expected[1597*28:1630*28])
        self.assertEqual(edited['slot_ranges'], [dict(first_frame=0, frames=13, slots=slots),
                                                dict(first_frame=20, frames=33, slots=slots)])

    def test_bed_instance_splice(self):
        from fixtures.ac4_direct import BED_CONTINUE, assigned, bed_mask

        # Only the assignment boundary changes. The same four speakers
        # are first part of one bed, then independent pairs.
        together = assigned(0, (2, 2), (bed_mask(0x18), BED_CONTINUE))
        separate = assigned(0, (2, 2), (bed_mask(8), bed_mask(16)))
        report, pcm = self.run_file(together + separate, '--assignment', 'declared')
        self.assertEqual(pcm[:2048*16], pcm[2048*16:])
        both = [dict(kind='bed', speaker=s) for s in ('Ls', 'Rs', 'Lb', 'Rb')]
        pairs = both[:2] + [dict(s, instance=1) for s in both[2:]]
        self.assertEqual(report['slot_ranges'], [dict(first_frame=0, frames=2048, slots=both),
                                                dict(first_frame=2048, frames=2048, slots=pairs)])

    def test_fractional_clock_and_mp4(self):
        packets = [frame(5, i, index=3, independent=not i, dialnorm=92+i) for i in range(5)]
        raw = b''.join(packets)
        report, data = self.run_file(raw)
        self.assertEqual((report['stage'], report['frames']), ('resampled_imdct', 8008))
        self.assertEqual(report['input_dialnorm_dbfs'], {'min': -24, 'max': -23})
        check_pcm(self, 5, 3, struct.unpack('<40040f', data), units=5)
        self.assertEqual(self.run_file(raw, '--preroll', '2')[1], data[3203*20:])
        # Annex E.10–11. One version 1 presentation with a dynamic object group.
        body = bits([(31, 5), (1, 3), (0, 23), (4, 3), (1, 8), (0, 4), (4, 4), (0, 5)])
        dsi = dsi_v1(3, presentations=[bytes([1, len(body)]) + body])
        for start in (None, 2**35):
            edit = [(200, (start or 0) + 7990)]
            encoded, _ = movie([p[4:] for p in packets], [8008]*5, start=start, dsi=dsi,
                               edits=edit, movie_scale=240000, edit_version=int(start is not None),
                               sync=[True, False, False, False, False])
            flags = ('--coded-stream', '1')
            self.assertEqual(self.run_file(encoded, *flags), (report, data))
            self.assertEqual(self.run_file(encoded, *flags, '--timeline', 'movie')[1], data[1598*20:1638*20])

    def test_split_metadata_and_bounds(self):
        # A single gain DRC mode (Part 1 tables 71–75), then a dependent
        # gain update. Part 2 carries both in ac4_presentation_substream.
        config = [(0, 11), (0, 3)]
        gain = [(9, 6), (0, 1), (0, 2), (70, 7)]

        def presentation(sync):
            drc = [(1, 1)] + (config if sync else []) + gain
            size = sum(w for _, w in drc)
            header = [(1, 1), (0, 4), (0, 3), (0x80, 8), (88, 7), (0, 1), (size, 5), (0, 1)]
            return bits(header + drc + [(0, 2)])

        # One DE config with no speaker parameters, then one EMDF payload.
        payload = [(3, 5), (0, 5), (6, 3), (4, 5), (3, 2), (1, 8), (0, 1), (0x42, 8), (0, 5)]
        md = bits([(0, 4), (8, 7), (0, 1), (1, 1), (0, 7), (1, 1)] + payload)
        first = frame(3, 0, presentation=presentation(True), metadata=md)
        second = frame(3, 1, presentation=presentation(False), independent=False)
        report, data = self.run_file(first + second)
        self.assertEqual(report['input_dialnorm_dbfs'], {'min': -22, 'max': -22})
        self.assertEqual(report['input_metadata'], dict(drc_frames=2, dialogue_frames=1, emdf_payloads=1))
        self.assertEqual(data, self.run_file(frame(3, 0) + frame(3, 1))[1])
        # An independent presentation in a dependent AU starts fresh DRC
        # state. Its next update may inherit that config even though the
        # first AU had no tools.
        fresh = frame(3, 1, independent=False, pres_independent=True, presentation=presentation(True))
        follow = frame(3, 2, independent=False, presentation=presentation(False))
        report, _ = self.run_file(frame(3, 0) + fresh + follow)
        self.assertEqual(report['input_metadata']['drc_frames'], 2)
        self.run_file(frame(3, 0) + second, reject=True)
        for bad in (frame(3, 0, presentation=presentation(True)[:-1]),
                    frame(3, 0, metadata=md[:-1]), frame(3, 0, metadata=b''),
                    frame(3, 0, audio=audio_data(3, 13)[:-1])):
            self.run_file(bad + second, reject=True)

    def test_substream_alignment_and_frame_padding(self):
        # §6.2.2.2 permits fill inside audio_size. Part 1 table 2 also
        # allows fill after all substreams, outside their declared sizes.
        pres = bits([(0, 1), (96, 7), (0, 1), (1, 5), (0, 4)])
        md = bits([(0, 4), (1, 7), (0, 3)])
        plain = frame(2, 0)
        expected = self.run_file(plain)
        self.assertEqual(self.run_file(frame(2, 0, audio=audio_data(2, 13) + b'\x55')), expected)
        padded = plain[:2] + struct.pack('>H', len(plain) - 3) + plain[4:] + b'\x55'
        self.assertEqual(self.run_file(padded), expected)
        # Within either substream only the final partial byte may remain.
        self.run_file(frame(2, 0, presentation=pres + b'\x55'), reject=True)
        self.run_file(frame(2, 0, metadata=md + b'\x55'), reject=True)

    def test_exclusive_profile(self):
        first = frame(5, 1)
        self.run_file(first, kind='ac4-asf', reject=True)
        bed = [(0b0111, 4), (0, 3)]  # Two-object bed assignment.
        for bad in (surround.frame(3, 1), frame(5, 1, ajoc=True), frame(2, 1, assignment=bed),
                    frame(2, 1, assignment=[(3, 2)]), frame(2, 1, alternative=True),
                    frame(2, 1, independent=False), frame(2, 1, compat=0), frame(3, 1, compat=4),
                    first + frame(2, 2), first + frame(5, 3)):
            self.run_file(bad, reject=True)


if __name__ == '__main__':
    TOOL = sys.argv.pop(1)
    unittest.main()
