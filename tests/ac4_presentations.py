# SPDX-License-Identifier: Apache-2.0
"""AC-4 presentation selection on Part 1 channels and Part 2 direct objects."""
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

from ac4_ajoc_cli import AjocFile
from ac4_host import protected
from ac4_mono_cli import N, frame
from ac4_mp4 import bits
from ac4_objects_cli import check_pcm, frame as direct
from ac4_switch_cli import reference
from fixtures.ac4_adaptive import timing
from fixtures.ac4_hfr import _source
from fixtures.ac4_presentations import channels, multiplex, objects


DIRECT = dict(direct_objects=True, bind_oamd=True)
PAIR = (128, -64)  # Two independent bin-3 coefficients.


class Presentations(AjocFile):
    kind = 'ac4-asf'

    def check_tones(self, pcm, units, line, gains, *, preroll=0):
        self.assertEqual(len(pcm), N * (units - preroll) * len(gains))
        for channel, gain in enumerate(gains):
            signal = reference([(N, [(line, gain)])] * units)[N*preroll:]
            for actual, expected in zip(pcm[channel::len(gains)], signal):
                self.assertAlmostEqual(actual, expected, delta=2e-8)

    def test_channel_id_across_directory_changes(self):
        # At 1020, program 0 is independent while 7 depends on 1019.
        # Both keep their IMDCT overlap across the sequence wrap.
        for version, identifier, gain, dialnorm in ((0, 0, 256, -23), (1, 7, -256, -24)):
            packets = [channels(1019, version=version),
                       protected(channels(1020, version=version, independent=(True, False), order=(1, 0))),
                       channels(1, version=version)]
            stream = b''.join(packets)
            with library.ac4_reader(presentation_id=identifier) as reader:
                blocks = list(reader.decode(stream[i:i+3] for i in range(0, len(stream), 3)))
            self.assertEqual([b.sequence_counter for b in blocks], [1019, 1020, 1])
            self.assertEqual([b.independent for b in blocks], [True, False, True])
            indices = [0, 1, 0] if identifier == 0 else [1, 0, 1]
            self.assertEqual([b.presentation_index for b in blocks], indices)
            for i, b in enumerate(blocks):
                self.assertEqual((b.presentation_id, b.presentation_count), (identifier, 2))
                self.assertEqual((b.channels, b.speakers, b.input_dialnorm_dbfs), (1, ('C',), dialnorm))
                self.assertEqual((b.access_unit, b.start_sample, b.frames, b.sample_rate), (i, i*N, N, 44100))
                self.assertEqual((b.source_byte_offset, b.source_bytes),
                                 (sum(map(len, packets[:i])), len(packets[i])))
            self.check_tones([v for b in blocks for v in b.pcm], 3, 85, (gain,))

    def test_local_random_access(self):
        # Access at a nonzero sequence counter: only the selected audio,
        # presentation metadata and OAMD are independent of earlier frames.
        for build, options in ((channels, {}), (objects, DIRECT)):
            packet = build(17, independent=(False, True))
            with self.subTest(kind=build.__name__), library.ac4_reader(presentation_id=7, **options) as reader:
                block, = reader.decode([packet])
                self.assertEqual((block.sequence_counter, block.independent, block.presentation_index),
                                 (17, False, 1))
                if options:
                    self.assertTrue(block.drc_present)
                    self.assertEqual([u.x for u in block.object_updates], [51/62, 45/62])
                    self.check_tones(block.pcm, 1, 3, PAIR)
                else:
                    self.check_tones(block.pcm, 1, 85, (-256,))
            with library.ac4_reader(presentation_index=0, **options) as reader:
                with self.assertRaises(ooa.Error) as failed:
                    reader.push(packet)
                self.assertEqual(failed.exception.status_name, 'corrupt')

    def test_local_metadata_dependencies(self):
        # The selected audio is an I-frame. The presentation always
        # participates in decoding, while binding OAMD is optional.
        first = _source(direct(2, 15, index=3, independent=False), 3)
        for pres, oamd, stage in ((False, True, 'base'), (True, False, 'oamd')):
            second = direct(2, 15, index=3, pres_independent=pres, oamd_independent=oamd)
            packet = multiplex(15, 3, (first, _source(second, 3)))
            with library.ac4_reader(presentation_index=1, **DIRECT) as reader:
                with self.assertRaises(ooa.Error) as failed:
                    reader.push(packet)
                self.assertEqual((failed.exception.status_name, failed.exception.diagnostic['stage']),
                                 ('corrupt', stage))
            if not oamd:
                with library.ac4_reader(direct_objects=True, presentation_index=1) as reader:
                    block, = reader.decode([packet])
                    self.assertEqual((block.presentation_id, block.object_updates), (7, ()))
                    check_pcm(self, 2, 3, block.pcm)

    def test_splice_discards_previous_positions(self):
        # The global flag stays clear for both empty schedules. Holding
        # the prior positions is possible only within the same segment.
        empty = bits([(0b1100, 4)] + timing(0))

        def packet(seq):
            other = direct(2, seq, index=3, independent=seq == 5)
            selected = direct(2, seq, index=3, oamd=None if seq == 5 else empty)
            return multiplex(seq, 3, (_source(other, 3), _source(selected, 3)))

        with library.ac4_reader(presentation_id=7, **DIRECT) as reader:
            first, held = reader.decode([packet(5), packet(6)])
            self.assertEqual([u.x for u in first.object_updates], [0, 7/62])
            self.assertEqual((held.frames, held.object_updates), (1602, ()))
            reader.reset()
            with self.assertRaises(ooa.Error) as failed:
                list(reader.decode([packet(5), packet(0)]))
            d = failed.exception.diagnostic
            self.assertEqual((failed.exception.status_name, d['stage'], d['access_unit']), ('corrupt', 'oamd', 1))

    def test_channel_index_and_missing_id(self):
        packet = channels(0, version=1, ids=(None, 33), order=(1, 0), stereo=True)[4:]
        with library.ac4_reader(input_mode='access_unit', presentation_index=0) as reader:
            pair, = reader.decode([packet])
        self.assertEqual((pair.presentation_index, pair.presentation_id, pair.speakers), (0, 33, ('L', 'R')))
        self.assertEqual((pair.input_dialnorm_dbfs, pair.source_bytes), (-24, len(packet)))
        self.check_tones(pair.pcm, 1, 3, PAIR)
        with library.ac4_reader(input_mode='access_unit', presentation_index=1) as reader:
            mono, = reader.decode([packet])
        self.assertEqual((mono.presentation_index, mono.presentation_id, mono.speakers), (1, None, ('C',)))
        self.check_tones(mono.pcm, 1, 85, (256,))

    def test_unsupported_neighbor(self):
        # The first entry has Main + Associate or a disabled presentation.
        # Index 1 remains independently decodable in both directories.
        for unit, options in ((channels(0, order=(1, 0), stereo=True, associate=True), {}),
                              (objects(0, order=(1, 0), enabled=(True, False)), DIRECT)):
            with self.subTest(**options), library.ac4_reader(presentation_index=1, **options) as reader:
                b, = reader.decode([unit])
                self.assertEqual((b.presentation_index, b.presentation_count, b.presentation_id), (1, 2, 0))
                if options:
                    check_pcm(self, 2, 13, b.pcm)
                else:
                    self.check_tones(b.pcm, 1, 85, (256,))
            with library.ac4_reader(presentation_id=7, **options) as reader:
                with self.assertRaises(ooa.Error) as failed:
                    reader.push(unit)
                self.assertEqual(failed.exception.status_name, 'unsupported')

    def test_direct_metadata_and_shared_group(self):
        # The same two objects can carry two different presentation
        # loudness values and DRC configurations. Only the group supplies OAMD.
        for shared, physical in ((False, (4, 1, 2, 3, 5, 0)), (True, (3, 2, 0, 1))):
            units = [objects(i, independent=i == 0, order=order, shared=shared, physical=physical)
                     for i, order in enumerate(((0, 1), (1, 0)))]
            for source, identifier in enumerate((0, 7)):
                with library.ac4_reader(presentation_id=identifier, **DIRECT) as reader:
                    blocks = list(reader.decode(units))
                second_group = source == 1 and not shared
                positions = ((51/62, 34/62, .2), (45/62, 34/62, .2)) if second_group else (
                    (0, .5, 0), (7/62, .5, 0))
                self.assertEqual([b.presentation_index for b in blocks], [source, 1 - source])
                for b in blocks:
                    self.assertEqual((b.presentation_id, b.presentation_count), (identifier, 2))
                    self.assertEqual((b.input_dialnorm_dbfs, b.drc_present), ((-24, False), (-22, True))[source])
                    self.assertEqual((b.object_count, b.oamd_bound, b.speakers), (2, True, ()))
                    self.assertEqual([(u.signal_index, u.sample_offset, u.active, u.x, u.y, u.z)
                                      for u in b.object_updates],
                                     [(i, 0, True, *xyz) for i, xyz in enumerate(positions)])
                pcm = [v for b in blocks for v in b.pcm]
                if second_group:
                    self.check_tones(pcm, 2, 3, PAIR)
                else:
                    check_pcm(self, 2, 13, pcm, units=2)

    def test_missing_and_ambiguous_selection(self):
        # Part 1 membership IDs may repeat. Explicit Part 2 IDs are
        # unique within a TOC (§6.3.2.2.4a), independently of selection.
        repeated = channels(0, ids=(7, 7))
        for packet, selector in ((channels(0), {}), (objects(0), DIRECT),
                                 (channels(0), dict(presentation_index=2)),
                                 (channels(0, ids=(None, 7)), dict(presentation_id=0)),
                                 (frame(0, 1), dict(presentation_id=7)),
                                 (repeated, dict(presentation_id=7))):
            with self.subTest(**selector), library.ac4_reader(**selector) as reader:
                with self.assertRaises(ooa.Error) as failed:
                    reader.push(packet)
                self.assertEqual(failed.exception.status_name, 'unsupported')
        with library.ac4_reader(presentation_index=1) as reader:
            b, = reader.decode([repeated])
            self.assertEqual((b.presentation_index, b.presentation_id), (1, 7))
            self.check_tones(b.pcm, 1, 85, (-256,))
        with library.ac4_reader(presentation_index=1, **DIRECT) as reader:
            with self.assertRaises(ooa.Error) as failed:
                reader.push(objects(0, ids=(7, 7)))
            self.assertEqual((failed.exception.status_name, failed.exception.diagnostic['stage']),
                             ('corrupt', 'framing'))

    def test_dependent_history_stays_with_its_source(self):
        # Reusing another program's predictors would change both the
        # overlap samples and held object coordinates.
        for first, changed, options in (
                (objects(17), objects(18, independent=False, shared=True),
                 dict(presentation_id=7, **DIRECT)),
                (objects(17, ids=(None, None)),
                 objects(18, ids=(None, None), independent=False, order=(1, 0)),
                 dict(presentation_index=1, **DIRECT)),
                (channels(17, ids=(7, 7)), channels(18, ids=(7, 7), order=(1, 0), independent=False),
                 dict(presentation_index=1))):
            with self.subTest(options=options), library.ac4_reader(**options) as reader:
                self.assertIsNotNone(reader.push(first)[1])
                with self.assertRaises(ooa.Error) as error:
                    reader.push(changed)
                self.assertEqual(error.exception.status_name, 'unsupported')
                self.assertEqual(error.exception.diagnostic['access_unit'], 1)

    def test_independent_remap_and_dependent_metadata(self):
        # Move just one physical slot at a time; keep the selected ID
        # and the slot order within each substream unchanged.
        for slots in ((3, 1, 2, 0, 4, 5), (0, 4, 2, 3, 1, 5), (0, 1, 5, 3, 4, 2)):
            with self.subTest(slots=slots), library.ac4_reader(presentation_id=7, **DIRECT) as reader:
                expected = list(reader.decode([objects(17), objects(18)]))
                reader.reset(epoch=0)
                self.assertEqual(list(reader.decode([objects(17), objects(18, physical=slots)])), expected)
                reader.reset()
                reader.push(objects(17))
                with self.assertRaises(ooa.Error) as error:
                    reader.push(objects(18, physical=slots, independent=False))
                self.assertEqual(error.exception.status_name, 'unsupported')
        # No OAMD history is consumed by a signal-only reader.
        with library.ac4_reader(presentation_id=7, direct_objects=True) as reader:
            result = list(reader.decode([objects(17), objects(18, physical=(0, 4, 2, 3, 1, 5), independent=False)]))
            self.assertEqual(len(result), 2)

    def test_reset_after_selection_loss(self):
        # At index 3 one decoded interval is still pending when the ID
        # disappears. finish must retain the failure and discard that interval.
        for selector, first, changed, restart in (
                (dict(presentation_index=0), channels(17), channels(18, order=(1, 0)),
                 channels(22, order=(1, 0))),
                (dict(presentation_id=7, **DIRECT), objects(0, index=3),
                 objects(1, index=3, ids=(0, 8), independent=False), objects(0, order=(1, 0)))):
            with self.subTest(**selector), library.ac4_reader(epoch=12, **selector) as reader:
                used, block = reader.push(first)
                self.assertEqual(used, len(first))
                self.assertEqual(block is None, 'presentation_id' in selector)
                with self.assertRaises(ooa.Error) as failed:
                    reader.push(changed)
                d = failed.exception.diagnostic
                self.assertEqual((failed.exception.status_name, d['epoch'], d['byte'], d['access_unit']),
                                 ('unsupported', 12, len(first), 1))
                with self.assertRaises(ooa.Error) as sticky:
                    reader.finish()
                self.assertEqual(sticky.exception.diagnostic, d)
                reader.reset()
                b, = reader.decode([restart])
                self.assertEqual((b.epoch, b.access_unit, b.start_sample, b.source_byte_offset), (13, 0, 0, 0))
                self.assertEqual((b.presentation_index, b.presentation_id), (0, 7))
                if 'direct_objects' in selector:
                    self.check_tones(b.pcm, 1, 3, PAIR)
                else:
                    self.check_tones(b.pcm, 1, 85, (-256,))

    def test_cli_first_coded_frame(self):
        if not self.tool:
            self.skipTest('requires ooa_streams')
        report, data = self.run_file(channels(0, ids=(None, 7)), '--presentation', '0')
        self.assertEqual((report['presentation_index'], report['presentation_count'], report['presentation_id']),
                         (0, 2, None))
        self.check_tones(struct.unpack(f'<{N}f', data), 1, 85, (256,))

        stream = objects(0) + objects(1, independent=False, order=(1, 0))
        report, data = self.run_file(stream, '--presentation-id', '7', '--preroll', '1', kind='ac4-objects')
        self.assertEqual((report['presentation_index'], report['presentation_count'], report['presentation_id']),
                         (1, 2, 7))
        self.assertEqual((report['objects'], report['frames'], report['input_metadata']['drc_frames']), (2, N, 2))
        self.assertEqual(report['input_dialnorm_dbfs'], {'min': -22, 'max': -22})
        self.check_tones(struct.unpack(f'<{2*N}f', data), 2, 3, PAIR, preroll=1)
        for flags in ((), ('--presentation', '2'), ('--presentation-id', '5'), ('--presentation', '1')):
            self.run_file(stream, *flags, kind='ac4-objects', reject=True)

    def test_cli_invalid_options(self):
        if not self.tool:
            self.skipTest('requires ooa_streams')
        with tempfile.TemporaryDirectory() as directory:
            source, output = Path(directory) / 'input', Path(directory) / 'audio.f32le'
            source.write_bytes(channels(0))
            for flags in (('--presentation', '0', '--presentation-id', '7'),
                          ('--presentation-id', '7', '--presentation-id', '0'),
                          ('--presentation', '-1'), ('--presentation-id', str(2**32))):
                result = subprocess.run([*self.tool, 'decode', self.kind, source, output, *flags],
                                        capture_output=True)
                self.assertEqual(result.returncode, 2, result.stderr)
                self.assertFalse(result.stdout)
                self.assertFalse(output.exists())


if __name__ == '__main__':
    from python_wrapper_tests import preload_sanitizer
    preload_sanitizer(sys.argv[1])
    sys.path.insert(0, sys.argv[2])
    import ooa
    library = ooa.Library(sys.argv[1])
    Presentations.tool = sys.argv[3:]
    unittest.main(argv=sys.argv[:1])
