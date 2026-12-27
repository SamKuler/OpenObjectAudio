# SPDX-License-Identifier: Apache-2.0
"""Read AC-4 through the Python package and the versioned host ABI."""
import argparse
from dataclasses import replace
import sys
import unittest


def protected(packet):
    # Annex G. Divide the length field and payload followed by 16 zero bits.
    remainder = int.from_bytes(packet[2:], 'big') << 16
    while remainder.bit_length() > 16:
        remainder ^= 0x18005 << (remainder.bit_length() - 17)
    return b'\xac\x41' + packet[2:] + remainder.to_bytes(2, 'big')


class Availability(unittest.TestCase):
    def test_feature(self):
        capabilities = library.capabilities()
        report = library.capability_report()
        if 'ac4_direct_substreams' in ooa.FEATURES:
            tier = ('unavailable' if args.disabled or library.abi < (1, 64) else
                    'single' if library.abi < (1, 103) else 'multiple')
            self.assertEqual(library.ac4_direct_object_substreams(), tier)
            self.assertEqual(report['ac4_direct_object_substreams'], tier)
        object_features = ('ac4_ajoc_objects', 'ac4_ajoc_wet', 'ac4_ajoc_rates',
                           'ac4_ajoc_adaptive', 'ac4_ajoc_adaptive_core', 'ac4_direct_qmf',
                           'ac4_ajoc_group_timing', 'ac4_ajoc_slots', 'ac4_ajoc_substreams', 'ac4_main_groups')
        for feature, options, minor in (('ac4_asf', {}, 61),
                                        ('ac4_asf_multichannel', dict(multichannel=True), 62),
                                        ('ac4_asf_seven_channels', dict(seven_channels=True), 63),
                                        ('ac4_direct_objects', dict(direct_objects=True), 64),
                                        ('ac4_oamd', dict(direct_objects=True, bind_oamd=True), 64),
                                        ('ac4_ajoc_core', dict(ajoc='core'), 65),
                                        ('ac4_ajoc_objects', dict(ajoc='objects'), 65),
                                        ('ac4_ajoc_wet', dict(ajoc='wet'), 66),
                                        ('ac4_ajoc_rates', None, 68),
                                        ('ac4_ajoc_adaptive', dict(ajoc='adaptive'), 72),
                                        ('ac4_ajoc_adaptive_core', dict(ajoc='adaptive_core'), 73),
                                        ('ac4_direct_qmf', dict(direct_objects=True, direct_qmf=True), 75),
                                        ('ac4_oamd_precision', None, 79),
                                        ('ac4_oamd_zones', dict(direct_objects=True, bind_oamd=True,
                                                               bind_zones=True), 80),
                                        ('ac4_oamd_divergence', dict(direct_objects=True, bind_oamd=True,
                                                                    bind_divergence=True), 82),
                                        ('ac4_ajoc_group_timing', None, 83),
                                        ('ac4_ajoc_substreams', None, 131),
                                        ('ac4_main_groups', dict(ajoc='main', grouped_channels=True,
                                                                 bind_slots=True), 133),
                                        ('ac4_hfr', dict(direct_objects=True, hfr=True), 84),
                                        ('ac4_presentation', dict(presentation_index=0), 85),
                                        ('ac4_grouped_channels', dict(grouped_channels=True), 88),
                                        ('ac4_embedded', None, 89),
                                        ('ac4_oamd_width', dict(direct_objects=True, bind_oamd=True,
                                                               bind_width=True), 90),
                                        ('ac4_oamd_anchors', dict(direct_objects=True, bind_oamd=True,
                                                                 bind_anchors=True), 91),
                                        ('ac4_direct_lfe', dict(direct_objects=True, direct_lfe=True), 102),
                                        ('ac4_direct_substreams', None, 103),
                                        ('ac4_ajoc_slots', dict(ajoc='adaptive_core', bind_slots=True), 109),
                                        ('ac4_direct_slots', dict(direct_objects=True, bind_oamd=True,
                                                                  bind_slots=True), 109),
                                        ('ac4_distributed_beds', dict(direct_objects=True, bind_oamd=True,
                                                                      bind_slots=True, allow_distributed_beds=True), 112)):
            if minor >= 72 and feature not in ooa.FEATURES:  # Installed pre-adaptive package.
                continue
            backend = args.objects if feature in object_features else not args.disabled
            enabled = backend and library.abi >= (1, minor)
            self.assertEqual(capabilities[feature], enabled)
            self.assertEqual(report['features'][feature], enabled)
            if hasattr(library, 'feature_support'):
                self.assertIs(library.feature_support(feature), enabled if library.abi >= (1, minor) else None)
            if not enabled:
                with self.assertRaises(ooa.CapabilityError) as missing:
                    if options is None:  # Bitstream-driven extensions.
                        library.require(feature)
                    else:
                        library.ac4_reader(**options)
                self.assertEqual(missing.exception.feature, feature)
            else:
                library.require(feature)

    def test_explicit_opt_in(self):
        with self.assertRaises(TypeError):
            library.ac4_reader(multichannel='false')
        with self.assertRaises(TypeError):
            library.ac4_reader(seven_channels=1)
        if 'ac4_direct_lfe' in ooa.FEATURES:
            # Invalid reader options have the same diagnostic on older and disabled builds.
            with self.assertRaises(ValueError):
                library.ac4_reader(direct_objects=True, direct_lfe=True, grouped_channels=True)
            with self.assertRaises(TypeError):
                library.ac4_reader(direct_objects=True, direct_lfe=True, presentation_id='0')
        if 'ac4_distributed_beds' in ooa.FEATURES:
            with self.assertRaises(ValueError):
                library.ac4_reader(direct_objects=True, bind_oamd=True, allow_distributed_beds=True)
            with self.assertRaises(TypeError):
                library.ac4_reader(ajoc='adaptive', bind_slots=True, allow_distributed_beds=1)
        if 'ac4_hfr' in ooa.FEATURES:
            with self.assertRaises(TypeError):
                library.ac4_reader(direct_objects=True, hfr=1)
            for options in ({}, dict(multichannel=True), dict(seven_channels=True)):
                with self.assertRaises(ValueError):
                    library.ac4_reader(hfr=True, **options)

    def test_ajoc_selection(self):
        with self.assertRaises(TypeError):
            library.ac4_reader(ajoc=False)
        for invalid in ('', 'direct'):
            with self.assertRaises(ValueError):
                library.ac4_reader(ajoc=invalid)
        for mode in ('core', 'objects', 'wet', 'adaptive', 'adaptive_core'):
            for other in ('multichannel', 'seven_channels', 'direct_objects', 'bind_oamd'):
                with self.subTest(ajoc=mode, option=other), self.assertRaises(ValueError):
                    library.ac4_reader(ajoc=mode, **{other: True})

    def test_presentation_options(self):
        if 'ac4_presentation' not in ooa.FEATURES:
            self.skipTest('requires the ABI 1.85 Python package')
        with self.assertRaises(ValueError):
            library.ac4_reader(presentation_index=0, presentation_id=0)
        for name in ('presentation_index', 'presentation_id'):
            for value, error in ((False, TypeError), ('0', TypeError), (-1, ValueError), (2**32, ValueError)):
                with self.subTest(option=name, value=value), self.assertRaises(error):
                    library.ac4_reader(**{name: value})
            if not library.capabilities()['ac4_presentation']:
                with self.assertRaises(ooa.CapabilityError) as missing:
                    library.ac4_reader(**{name: 0})
                self.assertEqual(missing.exception.feature, 'ac4_presentation')


class Ac4Host(unittest.TestCase):
    def test_ordinary_object_clock(self):
        if 'ac4_hfr' not in ooa.FEATURES:
            self.skipTest('requires the ABI 1.84 Python package')
        from ooa.ac4 import Ac4Block
        from ac4_objects_cli import frame

        packet = frame(2, 0, index=3)
        options = dict(direct_objects=True, bind_oamd=True, epoch=17)
        with library.ac4_reader(**options) as reader:
            block, = reader.decode([packet])
        # Call the pre-1.84 constructor with its original positional arguments.
        legacy = Ac4Block(17, 0, 0, 0, 48000, 1601, 2, block.pcm, len(packet), 3, 0, True, 1, -24.,
                          False, False, 0, 0xffffffff, block.object_updates, True)
        self.assertEqual((block.rate_fraction, block.audio_frame_rate_index), (1, 3))
        self.assertEqual(block, legacy)
        if 'ac4_presentation' in ooa.FEATURES:
            self.assertEqual((block.presentation_index, block.presentation_count, block.presentation_id), (0, 1, None))
        if library.abi >= (1, 84):
            with library.ac4_reader(hfr=True, **options) as reader:
                self.assertEqual(list(reader.decode([packet])), [legacy])

    def test_presentation_lookahead(self):
        if 'ac4_presentation' not in ooa.FEATURES or library.abi < (1, 85):
            self.skipTest('requires AC-4 presentation selection')
        from ac4_ajoc_cli import frame as ajoc
        from ac4_objects_cli import frame as direct
        from fixtures.ac4_hfr import _source
        from fixtures.ac4_presentations import multiplex

        # The TOC alternates while each physical source stays put. At
        # this frame rate each push can return the previous AU's audio.
        units = [(direct(2, i, index=3, independent=i == 0, dialnorm=90+i),
                  ajoc(3, i, index=3, independent=i == 0, dialnorm=100+i)) for i in range(3)]
        orders = [(0, 1), (1, 0), (0, 1)]
        packets = [multiplex(i, 3, tuple(_source(p, 3) for p in pair), order=orders[i])
                   for i, pair in enumerate(units)]
        modes = [(0, dict(direct_objects=True, bind_oamd=True)), (1, dict(ajoc='core'))]
        if args.objects:
            modes.append((1, dict(ajoc='objects')))
        for source, mode in modes:
            with self.subTest(**mode), library.ac4_reader(**mode) as single:
                reference = list(single.decode(pair[source] for pair in units))
                self.assertEqual(len(reference), len(units))
                identifier = (0, 7)[source]
                expected = [replace(block, presentation_index=orders[i].index(source), presentation_count=2,
                                    presentation_id=identifier, source_byte_offset=sum(map(len, packets[:i])),
                                    source_bytes=len(packets[i])) for i, block in enumerate(reference)]
                with library.ac4_reader(**mode, presentation_id=identifier) as selected:
                    stream = b''.join(packets)
                    self.assertEqual(list(selected.decode([stream])), expected)
                    selected.reset(epoch=0)
                    self.assertEqual(list(selected.decode(packets, preroll=1)), expected[1:])

    def test_fragmented_preroll(self):
        if 'ac4_hfr' not in ooa.FEATURES or library.abi < (1, 84):
            self.skipTest('requires AC-4 HFR')
        from ac4_objects_cli import frame
        from fixtures.ac4_hfr import fragment

        # Both transmission rates yield 30000/1001 audio frames per second.
        for index, fraction in ((8, 2), (11, 4)):
            packets = [part for i in range(4)
                       for part in fragment(frame(2, i, index=3, independent=i == 0), index, fraction, i*fraction)]
            with self.subTest(fraction=fraction), library.ac4_reader(direct_objects=True, hfr=True) as reader:
                blocks = list(reader.decode(packets))
                self.assertEqual([b.access_unit for b in blocks], [i*fraction for i in range(4)])
                self.assertEqual([b.start_sample for b in blocks], [0, 1601, 3203, 4804])
                for count in (2, 3, 4):
                    reader.reset(epoch=0)
                    self.assertEqual(list(reader.decode([b''.join(packets)], preroll=count)), blocks[count:])
                # Preroll is relative to reset, even after push() delivered a block.
                reader.reset(epoch=0)
                for part in packets[:2*fraction]:
                    _, block = reader.push(part)
                self.assertEqual(block, blocks[0])
                self.assertEqual(list(reader.decode(packets[2*fraction:], preroll=2)), blocks[2:])

    def test_sync_frames(self):
        tools = md.metadata(((1, 1),) + md.DRC_CONFIG + md.GAINSET, md.INDEPENDENT)
        packets = [mono.frame(1019, 1, 44100, metadata=tools),
                   protected(mono.frame(1020, -1, 44100, independent=False)), mono.frame(1, 0, 44100)]
        stream = b''.join(packets)
        with library.ac4_reader(epoch=2**64 - 1) as reader:
            full = list(reader.decode([stream]))
            reader.reset(epoch=reader.epoch)
            self.assertEqual(list(reader.decode(stream[i:i+1] for i in range(len(stream)))), full)
            reader.reset(epoch=reader.epoch)
            remaining = memoryview(stream)
            for packet, expected in zip(packets, full):
                used, block = reader.push(remaining)
                self.assertEqual((used, block), (len(packet), expected))
                remaining = remaining[used:]
            self.assertEqual(len(remaining), 0)
            self.assertIs(reader.finish(), ooa.END)
            reader.reset()
            self.assertEqual(reader.epoch, 0)
        reader.close()
        with self.assertRaises(ooa.ClosedError):
            reader.finish()

        # Read all floats after destruction. The three spectra differ and overlap.
        self.assertEqual([b.sequence_counter for b in full], [1019, 1020, 1])
        self.assertEqual([b.independent for b in full], [True, False, True])
        self.assertEqual([(b.drc_present, b.dialogue_present) for b in full],
                         [(True, True), (False, False), (False, False)])
        reference = mono.reference()
        for i, block in enumerate(full):
            self.assertEqual((block.epoch, block.access_unit, block.lookahead_access_units), (2**64 - 1, i, 0))
            self.assertEqual((block.source_byte_offset, block.source_bytes),
                             (sum(map(len, packets[:i])), len(packets[i])))
            self.assertEqual((block.sample_rate, block.frame_rate_index, block.channels), (44100, 13, 1))
            self.assertEqual((block.channel_mode, block.speakers), (0, ('C',)))
            self.assertEqual((block.start_sample, block.frames, len(block.pcm)), (i * mono.N, mono.N, mono.N))
            for j, value in enumerate(block.pcm):
                self.assertAlmostEqual(value, reference[block.start_sample + j], delta=2e-8)

    def test_raw_samples_lookahead_and_preroll(self):
        # Five AUs at 30000/1001 fps. Change dialnorm every AU and attach
        # a frame-aligned EMDF payload to the last, drained AU.
        emdf = ((3, 5), (0, 5), (0b110, 3), (4, 5), (3, 2), (2, 8), (0, 1), (0x00ff, 16), (0, 5))
        raw = []
        for i in range(5):
            info = md.metadata(emdf=emdf if i == 4 else ())
            raw.append(rates.coded_frame(3, i, True, bytes([2 * (92 + i)]) + info[1:])[4:])
        dsi = bits([(0, 10), (1, 1), (3, 4), (1, 9), (1, 1), (0, 31), (1, 5), (0, 6)])
        data, offset = movie(raw, [8008] * 5, dsi=dsi, start=2**40 + 11)
        with library.ac4_reader(input_mode='access_unit', epoch=17) as reader:
            blocks = []
            for i, unit in enumerate(raw):
                used, block = reader.push(memoryview(data)[offset:offset + len(unit)])
                self.assertEqual(used, len(unit))
                offset += used
                if i == 0:
                    self.assertIsNone(block)
                else:
                    self.assertEqual(block.access_unit, i - 1)
                    blocks.append(block)
            blocks.append(reader.finish())
            self.assertIs(reader.finish(), ooa.END)
            self.assertIs(reader.finish(), ooa.END)
            for n in (1, 4, 5):
                reader.reset(epoch=17)
                self.assertEqual(list(reader.decode(raw, preroll=n)), blocks[n:])

        edges = [0, 1601, 3203, 4804, 6406, 8008]
        window = rates.window(1536)
        signals = [rates.reference(1536, k, gain, window) for k, gain in ((3, 128), (1, -64))]
        for i, block in enumerate(blocks):
            self.assertEqual((block.access_unit, block.sequence_counter, block.lookahead_access_units), (i, i, 1))
            self.assertEqual((block.source_byte_offset, block.source_bytes), (sum(map(len, raw[:i])), len(raw[i])))
            self.assertEqual((block.input_dialnorm_dbfs, block.emdf_payloads), (-(92 + i) / 4, int(i == 4)))
            self.assertEqual((block.sample_rate, block.frame_rate_index, block.channels), (48000, 3, 2))
            self.assertEqual((block.channel_mode, block.speakers), (1, ('L', 'R')))
            self.assertEqual((block.start_sample, block.frames), (edges[i], edges[i + 1] - edges[i]))
            self.assertEqual(len(block.pcm), 2 * block.frames)
            for j in (0, 1, 800, block.frames - 1):
                for ch, signal in enumerate(signals):
                    t = (edges[i] + j) * 960 / 1001
                    target = rates.filtered_at(signal, t, 48000 * 960 / 1001)
                    self.assertAlmostEqual(block.pcm[2 * j + ch], target, delta=5e-8)

    def test_diagnostic_and_reset(self):
        first, second = mono.frame(1, 1), protected(mono.frame(2, -1))
        bad_crc = second[:-1] + bytes([second[-1] ^ 1])
        with library.ac4_reader(epoch=28) as reader:
            for suffix, status in ((bad_crc, 'corrupt'), (second[:-1], 'truncated')):
                with self.assertRaises(ooa.Error) as failed:
                    list(reader.decode([first + suffix]))
                self.assertEqual(failed.exception.status_name, status)
                d = failed.exception.diagnostic
                self.assertEqual(d, reader.diagnostic())
                self.assertEqual((d['stage'], d['epoch'], d['byte'], d['access_unit']),
                                 ('framing', reader.epoch, len(first), 1))
                with self.assertRaises(ooa.Error) as retry:
                    reader.push(first)
                self.assertEqual(retry.exception.diagnostic, d)
                reader.reset()
            # Reset while a chunk still contains a second AU.
            pending = reader.decode([bytearray(first + second)])
            prior = next(pending)
            reader.reset()
            self.assertEqual(list(pending), [])
            block, = reader.decode([first])
            self.assertEqual((block.epoch, block.access_unit, block.start_sample), (31, 0, 0))
            self.assertEqual(block.pcm, prior.pcm)

    def test_partial_input_and_ownership(self):
        first, second = rates.coded_frame(3, 1, True), protected(rates.coded_frame(3, 2, True))
        with library.ac4_reader() as reader:
            self.assertEqual(reader.push(b''), (0, None))
            self.assertEqual(reader.push(first[:-1]), (len(first) - 1, None))
            self.assertEqual(reader.push(first[-1:] + second), (1, None))
            used, leading = reader.push(second)
            self.assertEqual(used, len(second))
            last = reader.finish()
            self.assertIs(reader.finish(), ooa.END)
            reader.reset(epoch=0)
            self.assertEqual(list(reader.decode([first + second], preroll=1)), [last])
            reader.reset(epoch=0)
            self.assertEqual(list(reader.decode([first, second])), [leading, last])
            with self.assertRaises(ooa.Error) as ended:
                reader.push(first)
            self.assertEqual(ended.exception.status_name, 'invalid_state')

    def test_rejected_input_and_suspended_chunks(self):
        first, second = mono.frame(1, 1), protected(mono.frame(2, -1))
        with library.ac4_reader(input_mode='access_unit') as raw:
            with self.assertRaises(ooa.Error) as empty:
                list(raw.decode([b'']))
            self.assertEqual(empty.exception.status_name, 'invalid_argument')
            used, expected = raw.push(first[4:])
            self.assertEqual((used, expected.access_unit), (len(first) - 4, 0))
        self.assertTrue(raw.closed)
        with library.ac4_reader() as reader:
            source = bytearray(first + second)
            pending = reader.decode([source])
            self.assertEqual(next(pending).pcm, expected.pcm)
            source[:] = bytes(len(source))
            pending.close()
            trailing = reader.finish()
            self.assertEqual((trailing.access_unit, trailing.source_byte_offset, trailing.source_bytes),
                             (1, len(first), len(second)))
            self.assertIs(reader.finish(), ooa.END)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('library')
    parser.add_argument('python_dir')
    backend = parser.add_mutually_exclusive_group()
    backend.add_argument('--disabled', action='store_true')
    backend.add_argument('--objects', action='store_true', help='expect A-JOC object reconstruction')
    args = parser.parse_args()
    from python_wrapper_tests import preload_sanitizer
    preload_sanitizer(args.library)
    sys.path.insert(0, args.python_dir)
    import ooa
    if not args.disabled:
        import ac4_metadata_cli as md
        import ac4_mono_cli as mono
        import ac4_rate_cli as rates
        from ac4_mp4 import bits, movie
    library = ooa.Library(args.library)
    unittest.main(argv=sys.argv[:1], defaultTest='Availability' if args.disabled else None)
