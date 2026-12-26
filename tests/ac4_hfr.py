# SPDX-License-Identifier: Apache-2.0
"""Direct AC-4 objects in efficient high frame rate mode. TS 103 190-2 §§5.1.3, 5.11."""
from dataclasses import replace
from itertools import cycle, permutations
import sys
import unittest

from ac4_ajoc_cli import AjocFile
from ac4_host import protected
from ac4_metadata_cli import metadata
from ac4_mp4 import bits
from ac4_objects_cli import audio_data, check_pcm, frame
from ac4_precision import move
from ac4_rate_cli import LENGTHS, TICKS, filtered_at
from ac4_snf_cli import FILLED
from ac4_switch_cli import reference
from fixtures.ac4_adaptive import position, timing
from fixtures.ac4_hfr import RATES, fragment


def decode(units, *, hfr=False, raw=False, qmf=False, bind=True):
    with library.ac4_reader(direct_objects=True, bind_oamd=bind, hfr=hfr, direct_qmf=qmf,
                            input_mode='access_unit' if raw else 'byte_stream') as reader:
        if raw:
            return list(reader.decode(unit[4:] for unit in units))
        data = b''.join(units)
        return list(reader.decode(data[i:i+7] for i in range(0, len(data), 7)))


def oamd(fields):
    return bits([(1, 1), (1, 1), (0, 2)] + fields)


class DirectHfr(AjocFile):
    kind = 'ac4-objects'

    def test_table_18(self):
        orders = cycle(permutations(range(3)))
        for (index, fraction), audio in RATES.items():
            # The third group refreshes just OAMD. The next I-frame retains
            # the overlap and filter history, unlike a sequence-zero splice.
            plain = [frame(2, i, index=audio, independent=i in (0, 3), dialnorm=92+i,
                           oamd_independent=i in (0, 2, 3)) for i in range(5)]
            order = next(orders)
            groups = [fragment(unit, index, fraction, i*fraction, order=order) for i, unit in enumerate(plain)]
            packets = [p for group in groups for p in group]
            for qmf in qmf_modes:
                expected = decode(plain, qmf=qmf)
                for raw in (False, True):
                    with self.subTest(index=index, fraction=fraction, qmf=qmf, raw=raw):
                        # Mix AC40 and AC41; raw MP4 AUs omit both sync header and CRC.
                        source = packets if raw else [protected(p) if i % 2 else p for i, p in enumerate(packets)]
                        blocks = decode(source, hfr=True, raw=raw, qmf=qmf)
                        self.assertEqual(len(blocks), 5)
                        offset = 0
                        for i, (block, ref) in enumerate(zip(blocks, expected)):
                            au = i*fraction
                            size = sum(len(p) - (4 if raw else 0) for p in source[au:au+fraction])
                            lo, hi = au*TICKS[index]//5, (au+fraction)*TICKS[index]//5
                            self.assertEqual((block.start_sample, block.frames), (lo, hi-lo))
                            self.assertEqual(block.pcm, ref.pcm)
                            self.assertEqual(block, replace(
                                ref, access_unit=au, sequence_counter=au, source_byte_offset=offset,
                                source_bytes=size, frame_rate_index=index, rate_fraction=fraction,
                                audio_frame_rate_index=audio,
                                lookahead_access_units=(ref.lookahead_access_units+1)*fraction-1))
                            offset += size
                        if not qmf and not raw:
                            # Direct cosine sums and independent FIR convolution.
                            check_pcm(self, 2, audio, [s for b in blocks for s in b.pcm], units=5)

    def test_wrap_and_external_updates(self):
        # 1020 -> 1 falls inside a group. Phase one has sample 1601, so
        # its final update lands well beyond the first transmission frame.
        updates = (timing(1, (0, 1), (4, 2)) + position(7) + move(2, 0, 0),
                   timing(0), timing(1, (50, 1)) + move(1, 0, 0))
        units = [frame(1, seq, index=3, independent=i == 0, oamd=oamd(updates[i]))
                 for i, seq in enumerate((1019, 1020, 1))]
        for index, fraction in ((8, 2), (11, 4)):
            seqs = (1020-fraction, 1020, fraction)
            # Finish the audio payload early and put all OAMD in the last slice.
            full_size = 2 + len(audio_data(1, 3)) + 2
            cuts = {1: (0,)*(fraction-1), 2: (full_size,)*(fraction-1)}
            packets = [p for u, s in zip(units, seqs) for p in fragment(u, index, fraction, s, cuts=cuts)]
            for qmf in qmf_modes:
                with self.subTest(index=index, qmf=qmf):
                    ref = decode(units, qmf=qmf)
                    blocks = decode(packets, hfr=True, qmf=qmf)
                    self.assertEqual([b.pcm for b in blocks], [b.pcm for b in ref])
                    self.assertEqual([b.sequence_counter for b in blocks], list(seqs))
                    self.assertEqual([b.frames for b in blocks], [1602, 1601, 1602])
                    self.assertEqual([[(u.sample_offset, u.ramp_samples, u.x) for u in b.object_updates]
                                      for b in blocks], [[(1, 512, 7/62), (129, 1536, 9/62)], [], [(1601, 512, 10/62)]])

    def test_presentation_and_audio_metadata(self):
        # A presentation independently introduces a one-mode DRC config,
        # then a gain update relies on it. DE and EMDF follow the audio.
        def presentation(initial):
            header = [(0, 1), (88, 7), (0, 1), (31 if initial else 17, 5), (0, 1), (1, 1)]
            return bits(header + [(0, 14)]*initial + [(9, 6), (0, 3), (70, 7), (0, 2)])

        payload = ((3, 5), (0, 5), (6, 3), (4, 5), (3, 2), (1, 8), (0, 1), (0x42, 8), (0, 5))
        md = metadata(drc=(), dialogue=((1, 1), (0, 7)), emdf=payload, prefix=((0, 4),))
        units = [frame(3, 0, index=3, metadata=md),
                 frame(3, 1, index=3, independent=False, pres_independent=True, presentation=presentation(True)),
                 frame(3, 2, index=3, independent=False, presentation=presentation(False))]
        end = 2 + len(audio_data(3, 3))
        groups = [fragment(u, 11, 4, i*4, cuts={2: (1, end-1, end+1)}) for i, u in enumerate(units)]
        blocks = decode([p for group in groups for p in group], hfr=True)
        self.assertEqual([(b.input_dialnorm_dbfs, b.drc_present, b.dialogue_present, b.emdf_payloads)
                          for b in blocks], [(-24, False, True, 1), (-22, True, False, 0), (-22, True, False, 0)])
        self.assertEqual([b.pcm for b in blocks], [b.pcm for b in decode(units)])

    def test_speaker_ramps_across_fragments(self):
        if not library.capabilities()['scene_render']:
            self.skipTest('Requires the loudspeaker scene renderer')
        from ac4_scene import CENTRE, LEFT, REAR_RIGHT, UP_LEFT, UP_REAR_RIGHT, metadata as positions
        from ooa.ac4_scene import render_objects

        # Move a single full-band signal through the floor and upper corners.
        # Ramps straddle transmission boundaries 400, 800, 1201 and the
        # audio frame boundary at 1601. CENTRE has an explicit -6 dB gain.
        times = (0, 384, 768, 1184, 1568, 1985, 2369, 2785, 3009)
        points = (LEFT, (62, 0, 0), CENTRE, (0, 62, 0), REAR_RIGHT,
                  UP_LEFT, (62, 0, 15), (0, 62, 15), UP_REAR_RIGHT)
        events = [(t if t < 1601 else t-1601, 96 if t else 0, [p]) for t, p in zip(times, points)]
        units = [frame(1, i, index=3, independent=i == 0, oamd=positions(*rows, independent=i == 0))
                 for i, rows in enumerate((events[:5], events[5:]))]
        for index, fraction in ((8, 2), (11, 4)):
            packets = [p for i, u in enumerate(units) for p in fragment(u, index, fraction, i*fraction)]
            for qmf in qmf_modes:
                blocks = decode(packets, hfr=True, qmf=qmf)
                source = blocks[0].pcm + blocks[1].pcm
                for layout, width, routes in (
                        ('2.0', 2, (0, 1, None, 0, 1, 0, 1, 0, 1)),
                        ('5.1', 6, (0, 1, 2, 4, 5, 0, 1, 4, 5)),
                        ('5.1.2', 8, (0, 1, 2, 4, 5, 6, 7, 6, 7)),
                        ('5.1.4', 10, (0, 1, 2, 4, 5, 6, 7, 8, 9))):
                    with self.subTest(fraction=fraction, layout=layout, qmf=qmf):
                        a, b = render_objects(library, blocks, layout=layout)
                        self.assertEqual([(o.start_sample, o.sample_count, len(o.planes)) for o in (a, b)],
                                         [(0, 1601, width), (1601, 1602, width)])
                        for ch in range(width):
                            out = a.planes[ch] + b.planes[ch]
                            self.assertEqual(any(out), ch != 3)  # No dedicated LFE in this stream.
                            levels = [float(ch == speaker) for speaker in routes]
                            levels[2] = 10**(-6/20) * (0.5**0.5 if width == 2 else levels[2])
                            previous = levels[0]
                            for k, (start, end) in enumerate(zip(times, (*times[1:], 3203))):
                                for t in range(start, end):
                                    w = min(1, (t-start+1)/97)
                                    gain = (1-w)*previous + w*levels[k]
                                    self.assertAlmostEqual(out[t], source[t]*gain, delta=2e-9)
                                previous = levels[k]

    def test_splice_phase_jump(self):
        # §5.11 Table 47. The zero inherits the next wire phase. The first
        # nonzero counter selects its own phase, even within this audio frame.
        for index, fraction, prior, successor, samples in (
                (8, 2, 0, 5, 1600), (11, 2, 0, 3, 800), (11, 2, 2, 7, 802), (11, 4, 8, 17, 1603)):
            with self.subTest(index=index, prior=prior, successor=successor):
                audio = RATES[index, fraction]
                prefix = fragment(frame(1, 1, index=audio), index, fraction, prior) if prior else ()
                last = timing((samples-1) % 32, ((samples-1)//32, 1)) + position(26)
                splice = frame(1, 0, index=audio, oamd=oamd(last))
                group = fragment(splice, index, fraction, 0, next_seq=successor)
                following = frame(1, 1, index=audio, independent=False)
                tail = fragment(following, index, fraction, successor+fraction-1)
                blocks = decode(prefix + group + tail, hfr=True)
                block, after = blocks[-2:]
                self.assertEqual((block.sequence_counter, block.frames, after.start_sample),
                                 (0, samples, block.start_sample+samples))
                self.assertEqual(block.object_updates[0].sample_offset, samples-1)
                # Two full IMDCTs share one overlap. The FIR crosses all
                # piece boundaries, including the one with a phase change.
                n, ticks = LENGTHS[index], TICKS[index]
                signal = reference([(n*fraction, [(1, 8)])]*2, full=n*fraction)
                ratio = 5*n/ticks
                first_phase = prior+fraction if prior else 0
                phases = [first_phase, *range(successor, successor+2*fraction-1)]
                pcm = block.pcm + after.pcm
                start = 0
                for j, phase in enumerate(phases):
                    count = (phase+1)*ticks//5 - phase*ticks//5
                    for m in (0, 1, count//3, count//2, count-2, count-1):
                        t = j*n + (m - phase*ticks % 5 / 5)*ratio
                        self.assertAlmostEqual(pcm[start+m], filtered_at(signal, t, 48000*ratio), delta=5e-8)
                    start += count
                self.assertEqual(len(pcm), start)

    def test_all_splice_phases(self):
        # Each ordinary decode supplies the corresponding slice of the
        # waveform at one of the five possible resampling phases. A splice
        # takes its first slice from the inherited phase and the rest from
        # the phase selected by the nonzero counter.
        for index, fraction in ((8, 2), (11, 2), (11, 4)):
            audio, ticks = RATES[index, fraction], TICKS[index]
            fresh = frame(1, 0, index=audio)
            follow = frame(1, 1, index=audio, independent=False)
            for qmf in qmf_modes:
                reference_parts = []
                for phase in range(5):
                    units = [frame(1, phase, index=audio), frame(1, phase+1, index=audio, independent=False)]
                    head, tail = decode(units, qmf=qmf)
                    seq = phase*fraction
                    cut = (seq+1)*ticks//5 - seq*ticks//5
                    reference_parts.append((head.pcm[:cut], head.pcm[cut:], tail.pcm))
                for previous in range(1, 6):
                    prefix = fragment(fresh, index, fraction, previous*fraction)
                    left = reference_parts[(previous+1) % 5][0]
                    for phase, (_, right, after) in enumerate(reference_parts):
                        with self.subTest(index=index, fraction=fraction, qmf=qmf, previous=previous, phase=phase):
                            splice = fragment(fresh, index, fraction, 0, next_seq=phase*fraction+1)
                            tail = fragment(follow, index, fraction, (phase+1)*fraction)
                            _, b, c = decode(prefix + splice + tail, hfr=True, qmf=qmf)
                            self.assertEqual(b.pcm, left + right)
                            self.assertEqual(c.pcm, after)

    def test_noise_fill_uses_first_transmission_counter(self):
        # The integer-length output eliminates any SRC phase difference.
        def unit(seq):
            return frame(1, seq, index=2, audio=FILLED)

        ref, = decode([unit(20)])
        other, = decode([unit(5)])
        block, = decode(fragment(unit(5), 10, 4, 20), hfr=True)
        self.assertNotEqual(ref.pcm, other.pcm)
        self.assertEqual(block.pcm, ref.pcm)

    def test_opt_in_and_delivery(self):
        self.assertTrue(library.capabilities()['ac4_hfr'])
        plain = [frame(3, i, index=8, independent=i == 0) for i in range(4)]
        packets = [p for i, u in enumerate(plain) for p in fragment(u, 11, 2, i*2)]
        with self.assertRaises(ooa.Error) as error:
            decode(packets)
        self.assertEqual(error.exception.status_name, 'unsupported')
        self.assertEqual(decode(plain, hfr=True), decode(plain))
        for qmf in qmf_modes:
            preview = 5 if qmf else 3
            ref = decode(plain, qmf=qmf, bind=False)
            with library.ac4_reader(direct_objects=True, direct_qmf=qmf, hfr=True) as reader:
                for i, packet in enumerate(packets):
                    used, block = reader.push(packet)
                    self.assertEqual(used, len(packet))
                    if i < preview or i % 2 == 0:
                        self.assertIsNone(block)
                    else:
                        self.assertEqual((block.access_unit, block.lookahead_access_units), (i-preview, preview))
                        self.assertEqual(block.pcm, ref[(i-preview)//2].pcm)
                        self.assertFalse(block.oamd_bound)
                for expected in ref[-(preview//2):]:
                    self.assertEqual(reader.finish().pcm, expected.pcm)
                self.assertIs(reader.finish(), ooa.END)

    def test_partial_group_and_reset(self):
        unit = frame(1, 0, index=3)
        first = fragment(unit, 11, 4, 0)
        second = fragment(frame(1, 1, index=3, independent=False), 11, 4, 4)
        ref, = decode([unit])
        with library.ac4_reader(direct_objects=True, bind_oamd=True, hfr=True) as reader:
            for length in range(1, 4):
                for packet in first + second[:length]:
                    self.assertEqual(reader.push(packet), (len(packet), None))
                with self.assertRaises(ooa.Error) as error:
                    reader.finish()
                self.assertEqual(error.exception.status_name, 'truncated')
                diag = error.exception.diagnostic
                self.assertEqual((diag['stage'], diag['access_unit'], diag['byte']),
                                 ('framing', 4, sum(map(len, first))))
                with self.assertRaises(ooa.Error) as retry:
                    reader.push(second[length])
                self.assertEqual(retry.exception.diagnostic, diag)
                reader.reset()
            reader.push(first[0])
            reader.reset(epoch=77)
            block, = reader.decode(first)
            self.assertEqual((block.epoch, block.access_unit, block.start_sample, block.source_byte_offset),
                             (77, 0, 0, 0))
            self.assertEqual((block.pcm, block.object_updates), (ref.pcm, ref.object_updates))

    def test_bad_fragments_and_payloads(self):
        unit = frame(1, 0, index=3)
        first = fragment(unit, 11, 4, 0)
        packets = fragment(unit, 11, 4, 4)
        swapped = fragment(unit, 11, 4, 4, order=(1, 0, 2))
        changed = fragment(frame(2, 1, index=3), 11, 4, 4)
        split = fragment(unit, 11, 4, 4, cuts={0: (1, 2, 2)})
        short = fragment(frame(1, 1, index=3, audio=audio_data(1, 3)[:-1]), 11, 4, 4)
        late = fragment(frame(1, 1, index=3, oamd=oamd(timing(2, (50, 1)) + position(10))), 11, 4, 4)
        for case, suffix, status, stage in (
                ('missing group', fragment(unit, 11, 4, 8), 'corrupt', 'base'),
                ('changed transmission rate', fragment(unit, 8, 2, 4), 'unsupported', 'base'),
                ('unfragmented splice', (unit,), 'unsupported', 'base'),
                ('missing start', packets[1:], 'corrupt', 'base'),
                ('gap', packets[:1]+packets[2:], 'corrupt', 'base'),
                ('early splice', packets[:1]+first, 'corrupt', 'base'),
                ('reordered', packets[:1]+swapped[1:], 'corrupt', 'base'),
                ('changed layout', packets[:1]+changed[1:], 'corrupt', 'base'),
                ('split presentation', split, 'unsupported', 'base'),
                ('short audio', short, 'corrupt', 'base'),
                ('update overrun', late, 'corrupt', 'oamd')):
            with self.subTest(case=case):
                with self.assertRaises(ooa.Error) as error:
                    decode(first + suffix, hfr=True)
                diag = error.exception.diagnostic
                self.assertEqual((error.exception.status_name, diag['stage'], diag['access_unit'], diag['byte']),
                                 (status, stage, 4, sum(map(len, first))))
        # A broken physical packet is located at that packet in either input mode.
        prefix = first + packets[:-1]
        for raw, status in ((False, 'truncated'), (True, 'corrupt')):
            with self.assertRaises(ooa.Error) as error:
                decode(prefix + (packets[-1][:-1],), hfr=True, raw=raw)
            diag = error.exception.diagnostic
            self.assertEqual((error.exception.status_name, diag['stage'], diag['access_unit'], diag['byte']),
                             (status, 'framing', 7, sum(map(len, prefix)) - 7*4*raw))

    def test_cli_preroll(self):
        if not self.tool:
            self.skipTest('Requires ooa_streams')
        for index, fraction in ((11, 2), (11, 4)):
            audio = RATES[index, fraction]
            units = [frame(5, i, index=audio, independent=i == 0, dialnorm=92+i) for i in range(5)]
            packets = [p for i, u in enumerate(units) for p in fragment(u, index, fraction, i*fraction)]
            for qmf in qmf_modes:
                kind = 'ac4-objects-qmf' if qmf else self.kind
                _, pcm = self.run_file(b''.join(units), kind=kind)
                raw = b''.join(packets)
                report, actual = self.run_file(raw, kind=kind)
                self.assertEqual(actual, pcm)
                self.assertEqual((report['access_units'], report['frames']), (5, TICKS[audio]))
                self.assertEqual((report['rate_fraction'], report['transmission_frames'],
                                  report['frame_rate_index'], report['audio_frame_rate_index']),
                                 (fraction, len(packets), index, audio))
                self.assertEqual(report['input_dialnorm_dbfs'], {'min': -24, 'max': -23})
                self.assertEqual(self.run_file(raw, '--preroll', '2', kind=kind)[1],
                                 pcm[2*TICKS[audio]//5*20:])
                self.run_file(b''.join(packets[:-1]), kind=kind, reject=True)


if __name__ == '__main__':
    from python_wrapper_tests import preload_sanitizer
    preload_sanitizer(sys.argv[1])
    sys.path.insert(0, sys.argv[2])
    import ooa
    library = ooa.Library(sys.argv[1])
    qmf_modes = (False, True) if library.capabilities()['ac4_direct_qmf'] else (False,)
    DirectHfr.tool = sys.argv[3:]
    unittest.main(argv=sys.argv[:1])
