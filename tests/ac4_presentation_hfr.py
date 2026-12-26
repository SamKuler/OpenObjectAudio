# SPDX-License-Identifier: Apache-2.0
"""Select an AC-4 program before assembling its audio and group OAMD fragments."""
from dataclasses import replace
import struct
import sys
import unittest

from ac4_ajoc_cli import AjocFile
from ac4_direct_qmf import direct
from ac4_hfr_movie import track
from ac4_host import protected
from ac4_movie_cli import CODED, MOVIE
from ac4_objects_cli import check_pcm
from ac4_rate_cli import TICKS
from coded_mp4_fixture import MovieTest
from fixtures.ac4_hfr import fragment
from fixtures.ac4_presentation_hfr import IDS, INDEX, config, packets, programs, slices
from fixtures.ac4_presentations import multiplex


FULL = dict(ajoc='adaptive')
CORE = dict(ajoc='adaptive_core')
DIRECT = dict(direct_objects=True, bind_oamd=True)
MODES = ((0, FULL, 'ac4-ajoc-adaptive'), (0, CORE, 'ac4-ajoc-adaptive-core'), (1, DIRECT, 'ac4-objects'))


def decode(units, **options):
    with library.ac4_reader(**options) as reader:
        return list(reader.decode(units))


def pcm(blocks):
    return b''.join(struct.pack(f'<{len(b.pcm)}f', *b.pcm) for b in blocks)


class PresentationHfr(AjocFile, MovieTest):
    def test_two_clocks(self):
        # Each input also appears at ordinary rate while its neighbour
        # requires four slices. Only fragmented selections opt into HFR.
        for fractions in ((4, 2), (2, 4), (1, 4), (4, 1)):
            units = programs(fractions)
            frames = packets(units, fractions)
            for source, mode, kind in MODES:
                fraction = fractions[source]
                reference = decode(units[source], **mode)
                for raw in (False, True):
                    with self.subTest(fractions=fractions, mode=kind, raw=raw):
                        self.check_selection(frames, source, fraction, mode, raw, reference)

    def check_selection(self, frames, source, fraction, mode, raw, reference):
        if raw:
            data = chunks = [p[4:] for p in frames]
        else:
            data = [protected(p) if i % 2 else p for i, p in enumerate(frames)]
            stream = b''.join(data)
            chunks = (stream[i:i+11] for i in range(0, len(stream), 11))
        blocks = decode(chunks, **mode, presentation_id=IDS[source], hfr=fraction > 1,
                        input_mode='access_unit' if raw else 'byte_stream')
        self.assertEqual(len(blocks), len(reference))
        offset = 0
        for i, (block, ref) in enumerate(zip(blocks, reference)):
            au = i*fraction
            size = sum(map(len, data[au:au+fraction]))
            # The first and last TOCs can list different programs at entry 0.
            ajoc_index = (1, 0, 1, 0, 0, 1, 0, 1)[au % 8]
            expected = replace(ref, pcm=None, access_unit=au, sequence_counter=au,
                               source_byte_offset=offset, source_bytes=size, rate_fraction=fraction,
                               frame_rate_index=INDEX, audio_frame_rate_index=ref.frame_rate_index,
                               lookahead_access_units=(ref.lookahead_access_units+1)*fraction-1,
                               presentation_count=2, presentation_id=IDS[source],
                               presentation_index=ajoc_index ^ source)
            self.assertEqual(replace(block, pcm=None), expected)
            self.assertEqual(block.pcm.tobytes(), ref.pcm.tobytes(), i)
            offset += size

        if mode == DIRECT:
            # Direct cosine synthesis and FIR convolution at the selected rate.
            check_pcm(self, 2, blocks[0].audio_frame_rate_index,
                      [s for b in blocks for s in b.pcm], units=len(blocks))
        else:
            self.check_ajoc(blocks, mode)

    def check_ajoc(self, blocks, mode):
        # The Core and Full schedules diverge in the final frame.
        width, last = (3, 49) if mode == CORE else (4, 261)
        for b, times in zip(blocks, ((9, 105), (), (blocks[2].frames-1,), (last,))):
            self.assertEqual((b.channels, b.lfe_first), (width, True))
            self.assertEqual([(u.signal_index, u.sample_offset) for u in b.object_updates],
                             [(ch, t) for t in times for ch in range(width)])
            self.assertTrue(all(any(b.pcm[ch::width]) for ch in range(width)))
        if mode == CORE:
            # An independently coded pair has the same two full-band input tones.
            tones = [direct(2, i, b.audio_frame_rate_index) for i, b in enumerate(blocks)]
            pairs = decode(tones, direct_objects=True, direct_qmf=True)
            self.assertEqual(len(blocks), len(pairs))
            for b, pair in zip(blocks, pairs):
                for ch in range(2):
                    self.assertEqual(b.pcm[1+ch::3], pair.pcm[ch::2])

    def check_failure(self, frames, options, status, stage, au):
        with self.assertRaises(ooa.Error) as failure:
            decode(frames, **options)
        self.assertEqual(failure.exception.status_name, status)
        d = failure.exception.diagnostic
        self.assertEqual((d['stage'], d['access_unit'], d['byte']), (stage, au, sum(map(len, frames[:au]))))

    def test_start_during_unselected_group(self):
        # Counter 2 starts an independent /2 program halfway through
        # the /4 program. The global random-access flag remains clear.
        for source, mode, kind in MODES:
            fractions = (2, 4) if source == 0 else (4, 2)
            units = programs(fractions)
            selected = units[source]
            selected[1:] = selected[:-1]
            frames = packets(units, fractions)[2:]
            solo = [p for i, unit in enumerate(selected[1:], 1) for p in fragment(unit, INDEX, 2, i*2)]
            with self.subTest(mode=kind):
                blocks = decode(frames, **mode, presentation_id=IDS[source], hfr=True)
                ref = decode(solo, **mode, hfr=True)
                first = blocks[0]
                self.assertEqual((first.access_unit, first.sequence_counter, first.start_sample, first.frames,
                                  first.independent), (0, 2, 0, 801, False))
                self.assertEqual(pcm(blocks), pcm(ref))
                self.assertEqual([b.object_updates for b in blocks], [b.object_updates for b in ref])

    def test_selected_end_of_stream(self):
        for fractions in ((4, 2), (2, 4)):
            units = programs(fractions)
            short = packets(units, fractions, reorder=False)[:-2]
            for source, mode in enumerate((FULL, DIRECT)):
                with self.subTest(fractions=fractions, source=source):
                    options = dict(**mode, presentation_index=source, hfr=True)
                    if fractions[source] == 2:
                        blocks = decode(short, **options)
                        self.assertEqual(pcm(blocks), pcm(decode(units[source][:-1], **mode)))
                        self.assertEqual([b.presentation_id for b in blocks], [IDS[source]]*(len(short)//2))
                    else:
                        self.check_failure(short, options, 'truncated', 'framing', len(short)-2)

    def test_selected_audio_size(self):
        fractions = (2, 4)
        units = programs(fractions)
        for damaged in (0, 1):
            frames = packets(units, fractions, bad_size=damaged)
            for source, mode in enumerate((FULL, DIRECT)):
                with self.subTest(damaged=damaged, source=source):
                    options = dict(**mode, presentation_id=IDS[source], hfr=True)
                    if damaged == source:
                        self.check_failure(frames, options, 'corrupt', 'base', 0)
                    else:
                        self.assertEqual(pcm(decode(frames, **options)), pcm(decode(units[source], **mode)))

    def test_group_offset_on_selected_clock(self):
        # The third A-JOC frame has samples 0..800. This update would fit
        # on the slower direct-object clock, which has its own OAMD stream.
        fractions = (2, 4)
        units = programs(fractions, group_offset=801)
        frames = packets(units, fractions)
        self.check_failure(frames, dict(**FULL, presentation_id=33, hfr=True), 'corrupt', 'oamd', 4)
        blocks = decode(frames, **DIRECT, presentation_id=1, hfr=True)
        self.assertEqual(pcm(blocks), pcm(decode(units[1], **DIRECT)))

    def test_index_changes_identity_in_continuation(self):
        # Identical properties and clocks. An index must still pin the ID.
        fractions = (4, 4)
        upmix, _ = programs(fractions)
        frames = packets((upmix, upmix), fractions)
        with library.ac4_reader(**FULL, presentation_index=1, hfr=True) as reader:
            self.assertEqual(reader.push(frames[0]), (len(frames[0]), None))
            with self.assertRaises(ooa.Error) as failure:
                reader.push(frames[1])
            self.assertEqual(failure.exception.status_name, 'unsupported')

    def test_substream_count_changes_in_continuation(self):
        # §5.1.3 fixes n_substreams across the entire transmission group.
        # Sharing leaves all three selected slots intact but removes two others.
        fractions = (4, 4)
        units = programs(fractions)[0][:1]
        options = dict(**FULL, presentation_id=33, hfr=True)

        def stream(shared):
            return [multiplex(i, INDEX, (s, s), ids=IDS, fractions=fractions, shared=shared)
                    for i, s in enumerate(slices(units, 4))]

        separate, shared = stream(False), stream(True)
        self.assertEqual(pcm(decode(separate, **options)), pcm(decode(shared, **options)))
        self.check_failure(separate[:1] + shared[1:], options, 'corrupt', 'base', 0)

    def test_movie(self):
        if not self.tool:
            self.skipTest('Requires ooa_streams')
        fractions = (4, 2)
        units = programs(fractions)
        frames = packets(units, fractions)
        for start in (None, 2**42 + 7):
            # Both codec clocks cross an AU boundary after transmission 11.
            # Begin just before it, replay after an edit gap and crop the tail.
            first = 12*TICKS[INDEX]//5 - 11
            cut = (25, (start or 0) + first*5 - 1)
            data = track(frames, INDEX, None, start=start, dsi=config(fractions), edits=[cut, (3, -1), cut])
            for source, mode, kind in MODES:
                with self.subTest(start=start, kind=kind):
                    ref = decode(units[source], **mode)
                    stride = 4*ref[0].channels
                    excerpt = pcm(ref)[first*stride:(first+25)*stride]
                    # DSI order is the reverse of the first TOC.
                    report, actual = self.run_file(data, *MOVIE, '--presentation', str(source), kind=kind)
                    self.assertEqual(actual, excerpt + bytes(3*stride) + excerpt)
                    self.assertEqual((report['decoded_access_units'], report['access_units'],
                                      report['frames'], report['empty_edit_frames']), (len(ref), 2, 53, 3))
                    if source == 0:
                        self.assertEqual((report['ajoc_downmix_count'], report['object_count']), (3, 4))
                    skip = 4//fractions[source]
                    coded, tail = self.run_file(data, *CODED, '--presentation-id', str(IDS[source]),
                                                '--preroll', str(skip), kind=kind)
                    self.assertEqual(tail, pcm(ref[skip:]))
                    for summary in (report, coded):
                        self.assertEqual((summary['presentation_index'], summary['presentation_count'],
                                          summary['presentation_id']), (1-source, 2, IDS[source]))
                        self.assertEqual((summary['frame_rate_index'], summary['audio_frame_rate_index'],
                                          summary['rate_fraction'], summary['transmission_frames']),
                                         (INDEX, ref[0].frame_rate_index, fractions[source], len(frames)))

    def test_movie_partial_group_and_clock(self):
        if not self.tool:
            self.skipTest('Requires ooa_streams')
        fractions = (4, 2)
        units = programs(fractions)
        frames = packets(units, fractions, reorder=False)[:-2]
        for start in (None, 17):
            data = track(frames, INDEX, None, start=start, dsi=config(fractions))
            # Full-directory inspection also assembles the unfinished A-JOC group.
            self.inspect(data, fmt='ac4-toc', reject=True)
            _, actual = self.run_file(data, *MOVIE, '--presentation', '1', kind='ac4-objects')
            self.assertEqual(actual, pcm(decode(units[1][:-1], **DIRECT)))
            self.run_file(data, *MOVIE, '--presentation', '0', kind='ac4-ajoc-adaptive', reject=True)
            wrong = track(frames, INDEX, None, start=start, dsi=config((4, 4)))
            self.run_file(wrong, *MOVIE, '--presentation', '1', kind='ac4-objects', reject=True)


if __name__ == '__main__':
    from python_wrapper_tests import preload_sanitizer
    preload_sanitizer(sys.argv[1])
    sys.path.insert(0, sys.argv[2])
    import ooa
    library = ooa.Library(sys.argv[1])
    PresentationHfr.tool = sys.argv[3:]
    unittest.main(argv=sys.argv[:1])
