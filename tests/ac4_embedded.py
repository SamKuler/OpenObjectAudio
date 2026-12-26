# SPDX-License-Identifier: Apache-2.0
"""AC-4 bitstream version 1: embedded presentation version 1 and shared audio."""
from dataclasses import replace
import sys
import unittest

from ac4_ajoc_cli import AjocFile, program as static_program
from ac4_grouped_channels import SPEAKERS, options, pcm
from ac4_hfr_ajoc import grouped
from ac4_host import protected
import ac4_metadata_cli as md
from ac4_objects_cli import frame as direct
from fixtures.ac4_adaptive import program as adaptive_program
from fixtures.ac4_embedded import channel, shared, wrap
from fixtures.ac4_grouped_channels import audio_metadata, frame as grouped_channel, presentation_data
from fixtures.ac4_hfr import RATES
from fixtures.ac4_wet import wet_program


DIRECT = dict(direct_objects=True, bind_oamd=True)
GAIN = ((1, 1),) + md.DRC_CONFIG + md.GAINSET
UPDATE = ((1, 1),) + md.GAINSET
WIDE = ((1, 1), (0, 11), (1, 3), (9, 6), (0, 1), (0, 2), (68, 7))
WIDE_UPDATE = ((1, 1),) + WIDE[3:]


def decode(units, **kwargs):
    with library.ac4_reader(**kwargs) as reader:
        return list(reader.decode(units))


def object_cases(index):
    # Use the same coded audio, matrix and OAMD bytes in both TOC formats.
    points = [direct(2, i, independent=i == 0, index=index, dialnorm=90+i) for i in range(4)]
    yield 'ac4-objects', DIRECT, points
    dry = static_program(3, index=index)
    yield 'ac4-ajoc-core', dict(ajoc='core'), dry
    yield 'ac4-ajoc-core', dict(ajoc='core'), static_program(4, index=index)
    if library.capabilities()['ac4_ajoc_objects']:
        yield 'ac4-ajoc-objects', dict(ajoc='objects'), dry
        yield 'ac4-ajoc-wet', dict(ajoc='wet'), wet_program(True, index=index)
        for units in (grouped(index, 37), adaptive_program(2, True, wet=True, index=index)):
            yield 'ac4-ajoc-adaptive-core', dict(ajoc='adaptive_core'), units
            yield 'ac4-ajoc-adaptive', dict(ajoc='adaptive'), units


def embedded(units, index, fraction):
    return [p for i, u in enumerate(units)
            for p in wrap(u, index, fraction=fraction, seq=i*fraction, identifier=33)]


class Embedded(AjocFile):
    def compare(self, packets, original, mode, index, fraction):
        reference = decode(original, **mode)
        self.assertEqual(len(reference), len(original))
        self.assertEqual(len(packets), len(original)*fraction)
        for raw in (False, True):
            if raw:
                units = chunks = [p[4:] for p in packets]
            else:
                units = [protected(p) if i % 2 else p for i, p in enumerate(packets)]
                stream = b''.join(units)
                chunks = (stream[i:i+5] for i in range(0, len(stream), 5))
            blocks = decode(chunks, **mode, presentation_id=33, hfr=fraction > 1,
                            input_mode='access_unit' if raw else 'byte_stream')
            self.assertEqual(len(blocks), len(reference))
            offset = 0
            for i, (block, ref) in enumerate(zip(blocks, reference)):
                au = i*fraction
                size = sum(map(len, units[au:au+fraction]))
                expected = replace(ref, pcm=None, presentation_id=33, access_unit=au, sequence_counter=au,
                                   source_byte_offset=offset, source_bytes=size, rate_fraction=fraction,
                                   frame_rate_index=index,
                                   lookahead_access_units=(1+ref.lookahead_access_units)*fraction-1)
                self.assertEqual(replace(block, pcm=None), expected)
                self.assertEqual(block.pcm.tobytes(), ref.pcm.tobytes(), (i, raw))
                offset += size

    def test_channels(self):
        # Index 13 carries no clock flags. Index 8 includes multiply
        # flags in both presentations and a fraction only in the inner one.
        for mode in SPEAKERS:
            opts = options(mode)
            opts.pop('hfr')
            for index, fraction in ((13, 1), (8, 2), (11, 4)):
                audio_index = RATES.get((index, fraction), index)
                frames = [dict(config=i, independent=i == 0, dialnorm=96+i) for i in range(4)]
                original = [grouped_channel(mode, i, index=audio_index, **f) for i, f in enumerate(frames)]
                for version in (0, 1):
                    with self.subTest(mode=mode, version=version, index=index):
                        packets = [channel(mode, i*fraction+j, index=index, fraction=fraction, identifier=33,
                                           sus_ver=version, **f) for i, f in enumerate(frames) for j in range(fraction)]
                        self.compare(packets, original, opts, index, fraction)

    def test_objects(self):
        for index, fraction in ((13, 1), (3, 1), (11, 2), (11, 4)):
            for kind, mode, units in object_cases(RATES.get((index, fraction), index)):
                with self.subTest(index=index, fraction=fraction, kind=kind):
                    self.compare(embedded(units, index, fraction), units, mode, index, fraction)

    def rejected(self, packets, status, **kwargs):
        with self.assertRaises(ooa.Error) as error:
            decode(packets, **kwargs)
        self.assertEqual(error.exception.status_name, status)
        return error.exception.diagnostic

    def test_inner_identity_and_extension_length(self):
        # Nonzero reserved bytes cross the 5-bit n_skip_bytes boundary.
        packets = [channel(1, 17, outer_id=17, identifier=0, enabled=True, reserved=bytes(range(40))),
                   channel(1, 18, outer_id=None, identifier=0, independent=False)]
        decoded = decode(packets, grouped_channels=True, presentation_id=0)
        self.assertEqual([b.presentation_id for b in decoded], [0, 0])
        plain = decode([channel(1, 17), channel(1, 18, independent=False)], grouped_channels=True)
        self.assertEqual([b.presentation_id for b in plain], [None, None])
        self.assertEqual(pcm(decoded), pcm(plain))
        self.rejected(packets, 'unsupported', grouped_channels=True, presentation_id=17)
        self.rejected([channel(1, enabled=False)], 'unsupported', grouped_channels=True)
        for change in (-1, 64):
            # The outer flags and substream table cannot complete an
            # undersized inner presentation or supply absent extension bytes.
            d = self.rejected([channel(1, length_delta=change)], 'corrupt', grouped_channels=True)
            self.assertEqual(d['stage'], 'framing')

    def test_outer_compatibility_and_opt_in(self):
        # The outer level describes the inner version-1 presentation.
        # Level 1 permits six tracks. Level 4 is reserved by Part 2.
        for compat in (1, 4):
            self.rejected([channel(6, compat=compat)], 'corrupt', **options(6))
        self.rejected([channel(0)], 'unsupported')
        self.rejected([channel(4)], 'unsupported', grouped_channels=True)
        self.rejected([channel(1, index=8, fraction=2)], 'unsupported', grouped_channels=True)

    def test_shared_programs(self):
        for legacy, version in ((False, 1), (True, 0)):
            packets = [shared(i, order=(i % 2, 1-i % 2), independent=i == 0, sus_ver=version, legacy=legacy)
                       for i in range(4)]
            modes = {33: dict(grouped_channels=True), 1: {} if legacy else dict(grouped_channels=True)}
            with self.subTest(legacy=legacy):
                with library.ac4_playback(modes) as playback:
                    pending = playback.decode([b''.join(packets)])
                    out = [next(pending)]
                    playback.select(1)
                    out.append(next(pending))
                    playback.select(33)
                    out.extend(pending)
                self.assertEqual([x.selected_id for x in out], [33, 1, 33, 33])
                for identifier, level in ((33, -22), (1, -23 if legacy else -24)):
                    blocks = [x.programs[identifier][0] for x in out]
                    self.assertEqual(blocks, decode(packets, presentation_id=identifier, **modes[identifier]))
                    self.assertEqual([b.input_dialnorm_dbfs for b in blocks], [level]*4)
                    self.assertEqual([b.presentation_index for b in blocks],
                                     [(i % 2) ^ (identifier == 1) for i in range(4)])
                for x in out:
                    self.assertEqual(pcm(x.programs[33]), pcm(x.programs[1]))
        self.rejected([shared(0, ids=(3, 3))], 'corrupt', grouped_channels=True, presentation_index=0)
        # The legacy presentation requires version-0 syntax for the shared bytes.
        self.rejected([shared(0, legacy=True, sus_ver=1)], 'corrupt', presentation_id=1)

    def test_legacy_random_access(self):
        # The shared audio is independent. Only the embedded presentation
        # needs earlier metadata, so the global flag must remain clear.
        local = shared(17, legacy=True, sus_ver=0, pres_independent=False)
        conflict = shared(17, legacy=True, sus_ver=0, pres_independent=False, global_sync=True)
        wrong_role = shared(17, legacy=True, sus_ver=0, classifier=4)
        legacy, = decode([local], presentation_id=1)
        self.assertEqual((legacy.independent, legacy.presentation_id, legacy.input_dialnorm_dbfs), (False, 1, -23))
        self.rejected([local], 'corrupt', grouped_channels=True, presentation_id=33)
        for identifier in (1, 33):
            opts = dict(grouped_channels=identifier == 33, presentation_id=identifier)
            self.rejected([conflict], 'corrupt', **opts)
            self.rejected([wrong_role], 'corrupt', **opts)

    def test_splice_and_substream_version(self):
        for version in (0, 1):
            initial = channel(0, 17, sus_ver=version)
            changed = channel(0, 18, sus_ver=1-version, independent=False)
            with library.ac4_reader(grouped_channels=True) as reader:
                reader.push(initial)
                with self.assertRaises(ooa.Error) as failed:
                    reader.push(changed)
                self.assertEqual((failed.exception.status_name, failed.exception.diagnostic['access_unit']),
                                 ('unsupported', 1))
                reader.reset()
                restart = channel(0, 0, sus_ver=1-version)
                fresh, = reader.decode([restart])
                reader.reset()
                _, splice = reader.decode([initial, restart])
                self.assertEqual((splice.sequence_counter, splice.start_sample), (0, fresh.frames))
                self.assertEqual(splice.pcm.tobytes(), fresh.pcm.tobytes())
            # An independent reconfiguration retains the transform overlap.
            pair = [initial, channel(0, 18, sus_ver=1-version)]
            same = [initial, channel(0, 18, sus_ver=version)]
            self.assertEqual(pcm(decode(pair, grouped_channels=True)), pcm(decode(same, grouped_channels=True)))
            # The version belongs to the entire coded frame, even when
            # the first transmission carries only one audio_size byte.
            fragments = [channel(0, i, sus_ver=v, index=8, fraction=2) for i, v in enumerate((version, 1-version))]
            d = self.rejected(fragments, 'corrupt', grouped_channels=True, hfr=True)
            self.assertEqual((d['access_unit'], d['byte']), (0, 0))

    def test_effective_metadata(self):
        # §§4.8.5.2 and 4.8.6 take dialnorm and DRC from the presentation.
        # The shared audio still provides its own dialogue and EMDF data.
        emdf = ((3, 5), (0, 5), (6, 3), (4, 5), (3, 2), (2, 8), (0, 1), (0x00ff, 16), (0, 5))
        for active in (False, True):
            p = presentation_data(0, 83, drc=WIDE if active else ((0, 1),))
            a = md.metadata(((0, 1),) if active else GAIN, md.INDEPENDENT, emdf)
            packet = channel(0, sus_ver=0, presentation=p, metadata=a)
            block, = decode([packet], grouped_channels=True)
            self.assertEqual((block.input_dialnorm_dbfs, block.drc_present, block.dialogue_present,
                              block.emdf_payloads), (-20.75, active, True, 1))

    def test_two_drc_histories(self):
        # One wideband gain in the presentation, eight subframes in the audio.
        first = channel(0, sus_ver=0, presentation=presentation_data(0, drc=WIDE), metadata=md.metadata(GAIN))
        update = presentation_data(0, drc=WIDE_UPDATE)
        inline = md.metadata(UPDATE)
        second = channel(0, 1, sus_ver=0, independent=False, presentation=update, metadata=inline)
        blocks = decode([first, second], grouped_channels=True)
        self.assertTrue(all(b.drc_present for b in blocks))
        for audio_sync in (False, True):
            reset = channel(0, 1, sus_ver=0, independent=audio_sync, pres_independent=not audio_sync,
                            presentation=update if audio_sync else None, metadata=None if audio_sync else inline)
            stale = channel(0, 2, sus_ver=0, independent=False, presentation=update, metadata=inline)
            d = self.rejected([first, reset, stale], 'corrupt', grouped_channels=True)
            self.assertEqual(d['access_unit'], 2)

    def test_inline_classifier(self):
        # §6.2.7.4. In version 0 the classifier implies either associated
        # main gain and mono pan, or dialog max gain and dialog pan.
        associated = ((1, 1), (12, 8), (0, 2), (12, 8))
        dialog = ((1, 1), (2, 2), (1, 1), (21, 8))
        for role, fields in ((2, associated), (4, dialog)):
            inline = md.metadata(prefix=((92, 7), (0, 1)) + fields + ((0, 2),), dialogue=md.INDEPENDENT)
            old = channel(0, sus_ver=0, classifier=role, metadata=inline)
            # In version 1 b_dialog is explicit and remains clear here.
            new = channel(0, sus_ver=1, classifier=role, metadata=audio_metadata(0, dialogue=md.INDEPENDENT))
            a, = decode([old], grouped_channels=True)
            b, = decode([new], grouped_channels=True)
            self.assertTrue(a.dialogue_present and b.dialogue_present)
            self.assertEqual(a.pcm.tobytes(), b.pcm.tobytes())
            self.rejected([channel(0, sus_ver=0, metadata=inline)], 'corrupt', grouped_channels=True)

    def test_fragment_metadata_role(self):
        # Only the effective metadata syntax must stay fixed. The explicit
        # complete-main classifier is equivalent to its absence.
        def packets(version, role):
            return [channel(0, i, index=11, fraction=2, sus_ver=version, classifier=role if i else None)
                    for i in range(2)]

        opts = dict(grouped_channels=True, hfr=True)
        for role in (3, 4):
            self.rejected(packets(0, role), 'corrupt', **opts)
        for version, role in ((0, 0), (1, 3), (1, 4)):
            clean, = decode(packets(version, None), **opts)
            block, = decode(packets(version, role), **opts)
            self.assertEqual(block.pcm.tobytes(), clean.pcm.tobytes())
            self.assertEqual((block.input_dialnorm_dbfs, block.frames), (-24, 800))

    def test_inline_loudness_length(self):
        # §6.2.7.3 puts b_rtllcomp and its optional eight-bit value
        # inside the version-0 audio extension. The next field is DC blocking.
        def packet(size, flag):
            fields = ((92, 7), (3, 2), (0, 16), (1, 1), (size, 5))
            if size:
                fields += ((flag << (size-1), size),)
            return channel(0, sus_ver=0, metadata=md.metadata(prefix=fields + ((0, 3),)))

        for size, flag in ((1, 0), (9, 1)):
            block, = decode([packet(size, flag)], grouped_channels=True)
            self.assertEqual(block.input_dialnorm_dbfs, -24)
        for size, flag in ((0, 0), (8, 1)):
            self.rejected([packet(size, flag)], 'corrupt', grouped_channels=True)

    def test_cli(self):
        if not self.tool:
            self.skipTest('requires ooa_streams')
        for kind, mode, units in object_cases(3):
            with self.subTest(kind=kind):
                packets = embedded(units, 11, 4)
                summary, data = self.run_file(b''.join(packets), '--presentation-id', '33', kind=kind)
                self.assertEqual((summary['presentation_id'], summary['rate_fraction'],
                                  summary['transmission_frames']), (33, 4, len(packets)))
                self.assertEqual(data, pcm(decode(units, **mode)))
        for legacy, version in ((False, 1), (True, 0)):
            packets = [shared(i, independent=i == 0, sus_ver=version, legacy=legacy) for i in range(2)]
            levels = []
            for identifier in (33, 1):
                report, data = self.run_file(b''.join(packets), '--presentation-id', str(identifier), kind='ac4-asf')
                levels.append(report['input_dialnorm_dbfs']['min'])
                self.assertEqual(data, pcm(decode(packets, grouped_channels=True, presentation_id=identifier)))
            self.assertEqual(levels, [-22, -23 if legacy else -24])


if __name__ == '__main__':
    from python_wrapper_tests import preload_sanitizer
    preload_sanitizer(sys.argv[1])
    sys.path.insert(0, sys.argv[2])
    import ooa
    library = ooa.Library(sys.argv[1])
    Embedded.tool = sys.argv[3:]
    unittest.main(argv=sys.argv[:1])
