# SPDX-License-Identifier: Apache-2.0
"""Part 2 SIMPLE/ASF channel groups, presentation metadata and mixed-rate playback."""
from dataclasses import replace
import struct
import sys
import unittest

from ac4_ajoc_cli import AjocFile
from ac4_host import protected
import ac4_metadata_cli as md
from ac4_mono_cli import frame as mono
from ac4_mp4 import bits
import ac4_objects_cli as direct
import ac4_rate_cli as rates
import ac4_surround_cli as surround
from fixtures.ac4_grouped_channels import audio_metadata, frame, mixed, multiband_drc, presentation_data, program
from fixtures.ac4_hfr import RATES, _source
from fixtures.ac4_presentation_hfr import IDS, INDEX


SPEAKERS = {0: ('C',), 1: ('L', 'R'), **surround.SPEAKERS}


def options(mode, fraction=1):
    return dict(grouped_channels=True, multichannel=3 <= mode <= 4, seven_channels=mode >= 5,
                hfr=fraction > 1)


def decode(units, **kwargs):
    with library.ac4_reader(**kwargs) as reader:
        return list(reader.decode(units))


def part1(mode, index, rate=48000):
    # The audio elements match. Part 1 uses its own inline TOC and metadata.
    if mode < 2:
        audio = direct.audio_data(mode+1, index)
        units = [rates.packet(index, i, mode == 1, audio) for i in range(5)]
    else:
        units = surround.program(mode, index, rate)
    return decode(units, seven_channels=True)


def pcm(blocks):
    return b''.join(struct.pack(f'<{len(b.pcm)}f', *b.pcm) for b in blocks)


class GroupedChannels(AjocFile):
    kind = 'ac4-asf'

    def check_clock(self, mode, units, blocks, index, fraction, rate=48000):
        audio_index = RATES.get((index, fraction), index)
        reference = part1(mode, audio_index, rate)
        self.assertEqual(len(blocks), 5)
        self.assertEqual(len(reference), len(blocks))
        offset = 0
        for i, (block, ref) in enumerate(zip(blocks, reference)):
            au = i*fraction
            size = sum(map(len, units[au:au+fraction]))
            expected = replace(ref, pcm=None, access_unit=au, sequence_counter=au, independent=i % 2 == 0,
                               source_byte_offset=offset, source_bytes=size, input_dialnorm_dbfs=-(96+i)/4,
                               frame_rate_index=index, rate_fraction=fraction,
                               lookahead_access_units=(1+ref.lookahead_access_units)*fraction-1)
            self.assertEqual(replace(block, pcm=None), expected)
            self.assertEqual((block.speakers, block.channel_mode), (SPEAKERS[mode], mode))
            self.assertEqual(block.pcm.tobytes(), ref.pcm.tobytes(), (mode, i))
            offset += size

    def test_full_rate_and_signal_order(self):
        for mode in SPEAKERS:
            rate = 44100 if mode >= 3 and mode % 2 else 48000
            units = [protected(p) if i % 2 else p for i, p in enumerate(program(mode, rate=rate))]
            stream = b''.join(units)
            with self.subTest(mode=mode, rate=rate):
                blocks = decode((stream[i:i+5] for i in range(0, len(stream), 5)), **options(mode))
                self.check_clock(mode, units, blocks, 13, 1, rate)
                # Also compare every output sample to direct cosine summation
                # of the hand-derived spectra, including LFE and the extra pair.
                samples = [x for block in blocks for x in block.pcm]
                if mode < 2:
                    direct.check_pcm(self, mode+1, 13, samples, units=5)
                else:
                    surround.check_pcm(self, mode, 13, samples)

    def test_fractional_clock_and_raw_aus(self):
        for mode in (0, 1, 4, 6, 10):
            for index, fraction in RATES:
                units = [p[4:] for p in program(mode, index=index, fraction=fraction)]
                with self.subTest(mode=mode, index=index, fraction=fraction):
                    with library.ac4_reader(input_mode='access_unit', **options(mode, fraction)) as reader:
                        blocks = list(reader.decode(units))
                        reader.reset(epoch=0)
                        self.assertEqual(list(reader.decode(units, preroll=2)), blocks[2:])
                    self.check_clock(mode, units, blocks, index, fraction)

    def rejected(self, units, status, **kwargs):
        with self.assertRaises(ooa.Error) as failed:
            decode(units, **kwargs)
        self.assertEqual(failed.exception.status_name, status)
        return failed.exception.diagnostic

    def test_profiles_and_compatibility(self):
        # Table 55 admits a 7.X group at levels 2, 3 and 7. The Part 1
        # 7.X compatibility code 4 is reserved in a version-1 presentation.
        for compat in (2, 3, 7):
            block, = decode([frame(6, compat=compat)], **options(6))
            self.assertEqual(block.speakers, SPEAKERS[6])
        for mode, compat in ((3, 0), (6, 1), (6, 4), (1, 5), (1, 6)):
            with self.subTest(mode=mode, compat=compat):
                self.rejected([frame(mode, compat=compat)], 'corrupt', **options(mode))
        for packet, opts in ((frame(0), {}), (frame(4), options(1)), (frame(6), options(4)),
                             (frame(2), options(4)), (frame(4, multiplier=True), options(4)),
                             (frame(1, alternative=True), options(1)),
                             (frame(1, index=INDEX, fraction=2), options(1)),
                             (direct.frame(2, 0), options(1)),
                             (frame(1), dict(direct_objects=True))):
            with self.subTest(opts=opts):
                self.rejected([packet], 'unsupported', **opts)

    def test_additional_pair_changes(self):
        # A 7.1 rear pair and a 7.1 wide pair have the same output width.
        first = frame(6)
        d = self.rejected([first, frame(8, 1)], 'unsupported', **options(6))
        self.assertEqual((d['access_unit'], d['byte']), (1, len(first)))
        fragments = [frame(mode, seq, index=INDEX, fraction=4) for seq, mode in enumerate((6, 8))]
        d = self.rejected(fragments, 'corrupt', **options(6, 4))
        self.assertEqual((d['access_unit'], d['byte']), (0, 0))

    def test_presentation_and_audio_tools(self):
        # Tables 168–169 in Part 1. Each DRC group has eight subframe gains.
        # Presentation DRC and substream DE carry distinct lengths and histories.
        keep = ((1, 1), (0, 1), (1, 1))
        emdf = ((3, 5), (0, 5), (6, 3), (4, 5), (3, 2), (2, 8), (0, 1), (0x00ff, 16), (0, 5))
        for mode in SPEAKERS:
            gains = md.GAINSET if mode < 2 else ((55, 6), (0, 1), (0, 2), (70, 7)) + ((2, 2),)*23
            drc = ((1, 1),) + md.DRC_CONFIG + gains
            de = md.INDEPENDENT if mode != 1 else md.INDEPENDENT[:3] + ((2, 3),) + md.INDEPENDENT[4:]
            first = frame(mode, presentation=presentation_data(mode, 89, drc=drc, mixes=True),
                          metadata=audio_metadata(mode, extended=True, dialogue=de))
            second = frame(mode, 1, independent=False,
                           presentation=presentation_data(mode, 91, drc=((1, 1),) + gains),
                           metadata=audio_metadata(mode, dialogue=keep, emdf=emdf))
            with self.subTest(mode=mode):
                blocks = decode([first, second], **options(mode))
                self.assertEqual([(b.input_dialnorm_dbfs, b.drc_present, b.dialogue_present, b.emdf_payloads)
                                  for b in blocks], [(-22.25, True, True, 0), (-22.75, True, True, 1)])
                plain = decode([frame(mode), frame(mode, 1, independent=False)], **options(mode))
                self.assertEqual(pcm(blocks), pcm(plain))

    def test_drc_uses_assembled_audio_clock(self):
        # 384 samples per transmission. The 768- and 1536-line transforms
        # have 3 and 6 gain subframes respectively, each 256 samples long.
        for fraction, subframes in ((2, 3), (4, 6)):
            def slices(count):
                p = presentation_data(6, drc=multiband_drc(count))
                return [frame(6, i, index=INDEX, fraction=fraction, presentation=p) for i in range(fraction)]

            with self.subTest(fraction=fraction):
                block, = decode(slices(subframes), **options(6, fraction))
                self.assertTrue(block.drc_present)
                self.assertEqual(block.frames, fraction*rates.TICKS[INDEX]//5)
                self.rejected(slices(1), 'corrupt', **options(6, fraction))

    def test_additional_data_boundary(self):
        # The A-DE presence flag immediately follows the immersive indicator
        # in a channel presentation. The 11 threshold/gain bits must fit.
        extra = bits([(0, 1), (1, 1), (0, 1), (12, 6), (6, 5)])
        packet = frame(4, presentation=presentation_data(4, 94, extra=extra))
        block, = decode([packet], **options(4))
        self.assertEqual(block.input_dialnorm_dbfs, -23.5)
        short = frame(4, presentation=presentation_data(4, 94, extra=extra[:1]))
        self.rejected([short], 'corrupt', **options(4))

    def test_separate_independence_flags(self):
        configured = presentation_data(0, drc=((1, 1),) + md.DRC_CONFIG + md.GAINSET)
        update = presentation_data(0, drc=((1, 1),) + md.GAINSET)
        start = audio_metadata(0, dialogue=md.INDEPENDENT)
        keep = audio_metadata(0, dialogue=((1, 1), (0, 1), (1, 1)))
        first = frame(0, presentation=configured, metadata=start)
        for audio_sync in (True, False):
            # Restart one stream while reading a dependent update on the other.
            second = frame(0, 1, independent=audio_sync, pres_independent=not audio_sync,
                           presentation=update if audio_sync else None, metadata=None if audio_sync else keep)
            third = frame(0, 2, independent=False, presentation=update, metadata=keep)
            with self.subTest(audio_sync=audio_sync), library.ac4_reader(**options(0)) as reader:
                reader.push(first)
                _, b = reader.push(second)
                self.assertEqual((b.independent, b.drc_present, b.dialogue_present),
                                 (False, audio_sync, not audio_sync))
                with self.assertRaises(ooa.Error) as failed:
                    reader.push(third)
                self.assertEqual((failed.exception.status_name, failed.exception.diagnostic['access_unit']),
                                 ('corrupt', 2))
                reader.reset()
                fresh, = reader.decode([first])
                self.assertEqual((fresh.epoch, fresh.access_unit, fresh.start_sample), (1, 0, 0))
            self.rejected([second], 'corrupt', presentation_index=0, **options(0))

    def test_predictors_belong_to_one_source(self):
        drc = ((1, 1),) + md.DRC_CONFIG + md.GAINSET
        update = ((1, 1),) + md.GAINSET
        keep = ((1, 1), (0, 1), (1, 1))
        inline = mono(17, 1, metadata=md.metadata(drc, md.INDEPENDENT))
        inline_next = mono(18, 1, independent=False, metadata=md.metadata(update, keep))
        start = dict(presentation=presentation_data(0, drc=drc), metadata=audio_metadata(0, dialogue=md.INDEPENDENT))
        dependent = dict(independent=False, presentation=presentation_data(0, drc=update),
                         metadata=audio_metadata(0, dialogue=keep))
        group = frame(0, 17, **start)
        group_next = frame(0, 18, **dependent)
        identified = frame(0, 17, identifier=3, **start)
        for index in (None, 0):
            opts = dict(presentation_index=index, **options(0))
            with self.subTest(selector=index):
                for first, second in ((inline, inline_next), (group, group_next),
                                      (identified, frame(0, 18, identifier=3, **dependent))):
                    _, block = decode([first, second], **opts)
                    self.assertTrue(block.drc_present and block.dialogue_present)
                for first, second in ((inline, group_next), (group, inline_next),
                                      (identified, frame(0, 18, identifier=4, **dependent)),
                                      (identified, frame(0, 18, identifier=3, swap=True, **dependent))):
                    d = self.rejected([first, second], 'unsupported', **opts)
                    self.assertEqual((d['access_unit'], d['byte']), (1, len(first)))
                # Independent presentation and audio can both move to new slots.
                normal = frame(0, 18, identifier=3, **start)
                swapped = frame(0, 18, identifier=3, swap=True, **start)
                self.assertEqual(decode([identified, swapped], **opts), decode([identified, normal], **opts))
        # Counter zero starts a fresh transform overlap and tool state.
        for first, restart in ((inline, frame(0, 0, **start)), (group, mono(0, 1)),
                               (identified, frame(0, 0, identifier=4, **start))):
            _, block = decode([first, restart], **options(0))
            fresh, = decode([restart], **options(0))
            self.assertEqual(block.pcm.tobytes(), fresh.pcm.tobytes())
            self.assertEqual(block.presentation_id, fresh.presentation_id)

    def test_single_group_global_flag(self):
        # A complete single presentation with independent audio and
        # presentation metadata must mark the first transmission as global.
        self.rejected([frame(0, 17, identifier=3, global_sync=False)], 'corrupt',
                      presentation_id=3, **options(0))
        self.rejected([frame(0, 17), frame(0, 18, global_sync=False)], 'corrupt', **options(0))
        fragments = [frame(0, i, index=INDEX, fraction=2, global_sync=i == 0) for i in range(4)]
        d = self.rejected(fragments, 'corrupt', **options(0, 2))
        self.assertEqual((d['access_unit'], d['byte']), (2, sum(map(len, fragments[:2]))))

    def test_global_flag_covers_unselected_programs(self):
        other = _source(direct.frame(2, 17, index=INDEX, independent=False), INDEX)
        def packet(flag):
            return frame(1, 17, index=INDEX, identifier=33, neighbor=(1, other), global_sync=flag)

        selection = dict(grouped_channels=True, presentation_id=33)
        block, = decode([packet(False)], **selection)
        self.assertFalse(block.independent)
        self.rejected([packet(True)], 'corrupt', **selection)

    def test_bounded_metadata(self):
        for mode, packet in (
                (1, frame(1, metadata=audio_metadata(1, dialogue=md.INDEPENDENT))),
                (0, frame(0, metadata=audio_metadata(0, dialogue=md.INDEPENDENT[:-1]))),
                (6, frame(6, presentation=presentation_data(6, mixes=True)[:-1])),
                (4, frame(4, presentation=presentation_data(4, drc=((0, 2),)))),
                (1, frame(1, presentation=presentation_data(1) + b'\x00')),
                (0, frame(0, metadata=audio_metadata(0) + b'\x00'))):
            with self.subTest(mode=mode):
                self.rejected([packet, frame(mode, 1)], 'corrupt', **options(mode))

    def test_mixed_playback(self):
        for mode, fractions in ((6, (4, 2)), (4, (2, 4)), (1, (4, 1))):
            ch, obj = fractions
            units = mixed(mode, fractions)
            configs = {IDS[0]: options(mode, ch),
                       IDS[1]: dict(direct_objects=True, bind_oamd=True, hfr=obj > 1)}
            with self.subTest(mode=mode, fractions=fractions):
                span = max(fractions)
                expected = [IDS[i % 2] for i in range(len(units)//span)]
                with library.ac4_playback(configs) as playback:
                    out = []
                    for interval in playback.decode([b''.join(units)]):
                        out.append(interval)
                        if len(out) < len(expected):
                            playback.select(expected[len(out)])
                self.assertEqual([x.selected_id for x in out], expected)
                for identifier in IDS:
                    blocks = [b for x in out for b in x.programs[identifier]]
                    solo = decode(units, presentation_id=identifier, **configs[identifier])
                    self.assertEqual(blocks, solo)
                bed = [b for x in out for b in x.programs[IDS[0]]]
                points = [b for x in out for b in x.programs[IDS[1]]]
                self.assertEqual([b.presentation_index for b in bed], [(i*ch//4) % 2 for i in range(4)])
                self.assertEqual([b.input_dialnorm_dbfs for b in bed], [-(96+i)/4 for i in range(4)])
                self.assertTrue(all(b.speakers == SPEAKERS[mode] and not b.object_updates for b in bed))
                self.assertTrue(all(b.object_count == len(b.object_updates) == 2 for b in points))
                for i, interval in enumerate(out):
                    start, end = (j*span*rates.TICKS[INDEX]//5 for j in (i, i+1))
                    self.assertEqual((interval.start_sample, interval.frames), (start, end-start))
                    for blocks in interval.programs.values():
                        self.assertEqual((blocks[0].start_sample, sum(b.frames for b in blocks)), (start, end-start))

    def test_truncated_group_and_recovery(self):
        units = mixed()
        with library.ac4_reader(presentation_id=IDS[0], **options(6, 4)) as reader:
            with self.assertRaises(ooa.Error) as failed:
                list(reader.decode(units[:-2]))
            d = failed.exception.diagnostic
            self.assertEqual((failed.exception.status_name, d['stage'], d['access_unit'], d['byte']),
                             ('truncated', 'framing', 12, sum(map(len, units[:12]))))
            reader.reset(epoch=42)
            self.assertEqual(list(reader.decode(units)),
                             decode(units, epoch=42, presentation_id=IDS[0], **options(6, 4)))
        points = decode(units[:-2], presentation_id=IDS[1], direct_objects=True, bind_oamd=True, hfr=True)
        self.assertEqual([b.access_unit for b in points], list(range(0, 14, 2)))

    def test_cli(self):
        if not self.tool:
            self.skipTest('requires ooa_streams')
        for mode in SPEAKERS:
            with self.subTest(mode=mode):
                summary, audio = self.run_file(b''.join(program(mode)))
                speakers = [summary['speaker']] if mode == 0 else summary['speakers']
                self.assertEqual(tuple(speakers), SPEAKERS[mode])
                self.assertEqual(summary['input_dialnorm_dbfs'], dict(min=-25, max=-24))
                self.assertEqual(audio, pcm(part1(mode, 13)))
        units = mixed()
        summary, audio = self.run_file(b''.join(units), '--presentation-id', str(IDS[0]), '--preroll', '1')
        self.assertEqual((summary['presentation_id'], summary['rate_fraction'], summary['audio_frame_rate_index'],
                          summary['transmission_frames']), (IDS[0], 4, 3, 16))
        blocks = decode(units, presentation_id=IDS[0], **options(6, 4))
        self.assertEqual(audio, pcm(blocks[1:]))
        self.run_file(b''.join(units), '--presentation-id', str(IDS[1]), reject=True)


if __name__ == '__main__':
    from python_wrapper_tests import preload_sanitizer
    preload_sanitizer(sys.argv[1])
    sys.path.insert(0, sys.argv[2])
    import ooa
    library = ooa.Library(sys.argv[1])
    GroupedChannels.tool = sys.argv[3:]
    unittest.main(argv=sys.argv[:1])
