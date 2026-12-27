# SPDX-License-Identifier: Apache-2.0
"""MPEG-H LC beds and objects over the Python host ABI with self-authored spectral vectors."""
import argparse
import math
from pathlib import Path
import sys
import unittest

from fixtures import mpegh_bed, mpegh_downmix as dmx, mpegh_explicit, mpegh_separate, mpegh_tns, mpegh_windows
from fixtures import mpegh_oam as oam
from fixtures.mpegh_fd import align, reference
from fixtures.mpegh_history import HISTORY
from mpegh_bed import track
from mpegh_downmix import ASYMMETRIC, ASYMMETRIC_CODING, FIVE_ONE, SEVEN_ONE_FOUR, mix, template_22_2
from mpegh_fd_cli import history_with_extension, roll_extension
from mpegh_mp4 import CFG, ROLL_CONFIG, STEREO, SYNC, TRIM, packet

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
from verify_mpegh_signal import BINS, N, PREROLL, RATE, frame, preroll

GAINS = ((188, 184), (-184, 180), (184, -184), (-176, -180))


def trimmed_mhas(cfg, units, trims):
    stream = SYNC + packet(1, cfg, 5)
    ranges = []
    for unit, (left, right) in zip(units, trims):
        if left or right:
            trim = 0xa000 + left if left else 0x8000 + right
            stream += packet(17, trim.to_bytes(2, 'big'), 5)
        audio = packet(2, unit, 5)
        ranges.append((len(stream), len(audio)))
        stream += audio
    return stream, ranges


class Availability(unittest.TestCase):
    def test_feature(self):
        capabilities = library.capabilities()
        report = library.capability_report()
        if hasattr(library, 'can_decode_mpegh_mae_hoa'):
            enabled = not args.disabled and library.abi >= (1, 133)
            self.assertEqual(library.can_decode_mpegh_mae_hoa(), enabled)
            self.assertEqual(report['mpegh_fd_mae_hoa'], enabled)
            if not enabled:
                with self.assertRaises(ooa.CapabilityError) as missing:
                    library.mpegh_reader(hoa=True, mae=True)
                self.assertEqual(missing.exception.feature, 'mpegh_fd_mae_hoa')
        if hasattr(library, 'can_decode_mpegh_object_hoa'):
            enabled = not args.disabled and library.abi >= (1, 132)
            self.assertEqual(library.can_decode_mpegh_object_hoa(), enabled)
            self.assertEqual(report['mpegh_fd_object_hoa'], enabled)
            if not enabled:
                with self.assertRaises(ooa.CapabilityError) as missing:
                    library.mpegh_reader(objects=True, hoa=True)
                self.assertEqual(missing.exception.feature, 'mpegh_fd_object_hoa')
        if hasattr(library, 'can_decode_mpegh_bed_hoa'):
            enabled = not args.disabled and library.abi >= (1, 131)
            self.assertEqual(library.can_decode_mpegh_bed_hoa(), enabled)
            self.assertEqual(report['mpegh_fd_bed_hoa'], enabled)
            if not enabled:
                with self.assertRaises(ooa.CapabilityError) as missing:
                    library.mpegh_reader(bed=True, hoa=True)
                self.assertEqual(missing.exception.feature, 'mpegh_fd_bed_hoa')
        if hasattr(library, 'can_decode_mpegh_fd_with_earcons'):
            enabled = not args.disabled and library.abi >= (1, 113)
            self.assertEqual(library.can_decode_mpegh_bed_22_2_indexed(), enabled)
            self.assertEqual(library.can_decode_mpegh_fd_with_earcons(), enabled)
            self.assertEqual(report['mpegh_fd_bed_22_2_indexed'], enabled)
            self.assertEqual(report['mpegh_fd_earcon'], enabled)
        if hasattr(library, 'can_decode_mpegh_fd_baseline'):
            enabled = not args.disabled and library.abi >= (1, 126)
            self.assertEqual(library.can_decode_mpegh_fd_baseline(), enabled)
            self.assertEqual(report['mpegh_fd_baseline'], enabled)
        if hasattr(library, 'can_reuse_mpegh_oam'):
            enabled = not args.disabled and library.abi >= (1, 112)
            self.assertEqual(library.can_reuse_mpegh_oam(), enabled)
            self.assertEqual(report['mpegh_fd_oam_reuse'], enabled)
        if hasattr(library, 'can_reuse_mpegh_oam_preroll'):
            enabled = not args.disabled and library.abi >= (1, 125)
            self.assertEqual(library.can_reuse_mpegh_oam_preroll(), enabled)
            self.assertEqual(report['mpegh_fd_oam_preroll'], enabled)
        if hasattr(library, 'can_decode_mpegh_oam_priority'):
            enabled = not args.disabled and library.abi >= (1, 115)
            self.assertEqual(library.can_decode_mpegh_oam_priority(), enabled)
            self.assertEqual(report['mpegh_fd_oam_priority'], enabled)
        if hasattr(library, 'can_decode_mpegh_spread_priority'):
            enabled = not args.disabled and library.abi >= (1, 121)
            self.assertEqual(library.can_decode_mpegh_spread_priority(), enabled)
            self.assertEqual(report['mpegh_fd_spread_priority'], enabled)
        if hasattr(library, 'can_decode_mpegh_fixed_spread_refresh'):
            enabled = not args.disabled and library.abi >= (1, 122)
            self.assertEqual(library.can_decode_mpegh_fixed_spread_refresh(), enabled)
            self.assertEqual(report['mpegh_fd_fixed_spread_refresh'], enabled)
        if hasattr(ooa, 'MPEGH_FD_BED_22_2'):
            enabled = not args.disabled and library.abi >= (1, 111)
            self.assertEqual(library.can_decode_mpegh_bed_22_2(), enabled)
            self.assertEqual(report['mpegh_fd_bed_22_2'], enabled)
        for feature, minor in (('mpegh_fd', 63), ('mpegh_fd_dependent', 64), ('mpegh_fd_short', 65),
                               ('mpegh_fd_kbd', 66), ('mpegh_fd_tns', 66),
                               ('mpegh_fd_separate', 69), ('mpegh_fd_bed', 70), ('mpegh_fd_objects', 71),
                               ('mpegh_fd_spread', 74), ('mpegh_fd_hoa', 76), ('mpegh_fd_element_lengths', 76),
                               ('mpegh_fd_mae', 77), ('mpegh_fd_mae_position', 78), ('mpegh_fd_mae_downmix', 78),
                               ('mpegh_fd_hoa_higher', 82), ('mpegh_fd_prediction', 83),
                               ('mpegh_fd_hoa_variable', 86), ('mpegh_fd_hoa_vectors', 87),
                               ('mpegh_fd_bed_downmix', 108)):
            if minor >= 71 and feature not in ooa.FEATURES:  # Older installed Python package.
                continue
            enabled = not args.disabled and library.abi >= (1, minor)
            if library.abi >= (1, minor):
                self.assertIn(feature, capabilities)
            self.assertEqual(capabilities.get(feature, False), enabled)
            self.assertEqual(report['features'].get(feature, False), enabled)
        if args.disabled:
            with self.assertRaises(ooa.CapabilityError) as missing:
                library.mpegh_reader()
            self.assertEqual(missing.exception.feature, 'mpegh_fd')
        else:
            library.require('mpegh_fd')
        for mode in ('bed', 'objects', 'spread', 'hoa', 'mae'):
            feature = 'mpegh_fd_' + mode
            if feature in capabilities and not capabilities[feature]:
                with self.assertRaises(ooa.CapabilityError) as missing:
                    options = dict(objects=True, spread=True) if mode == 'spread' else {mode: True}
                    if mode == 'mae':
                        options['bed'] = True
                    library.mpegh_reader(**options)
                self.assertEqual(missing.exception.feature, feature)

    def test_bed_downmix_options(self):
        feature = 'mpegh_fd_bed_downmix'
        if feature not in ooa.FEATURES:
            self.skipTest('older installed Python package')
        for mode in ({}, dict(objects=True), dict(hoa=True)):
            with self.subTest(mode=mode), self.assertRaises(ValueError):
                library.mpegh_reader(downmix_layout=2, **mode)
        for target, error in ((False, TypeError), (0, ValueError), (64, ValueError)):
            with self.subTest(target=target), self.assertRaises(error):
                library.mpegh_reader(bed=True, downmix_layout=target)
        if args.disabled or library.abi < (1, 108):
            with self.assertRaises(ooa.CapabilityError) as missing:
                library.mpegh_reader(bed=True, downmix_layout=2)
            self.assertEqual((missing.exception.feature, missing.exception.recognized),
                             (feature, library.abi >= (1, 108)))

    def test_interactive_matrix_options(self):
        if not hasattr(library, 'can_decode_mpegh_mae_downmix_matrix'):
            self.skipTest('older installed Python package')
        enabled = not args.disabled and library.abi >= (1, 130)
        self.assertIs(library.can_decode_mpegh_mae_downmix_matrix(), enabled)
        with self.assertRaises(ValueError):
            library.mpegh_reader(bed=True, mae=True, downmix_layout=2, separate_beds=True)
        if not enabled:
            with self.assertRaises(ooa.CapabilityError) as missing:
                library.mpegh_reader(bed=True, mae=True, downmix_layout=2)
            self.assertEqual((missing.exception.feature, missing.exception.recognized),
                             ('mpegh_fd_mae_downmix_matrix', library.abi >= (1, 130)))

    def test_downmix_eq_options(self):
        if not hasattr(library, 'can_decode_mpegh_downmix_eq'):
            self.skipTest('older installed Python package')
        enabled = not args.disabled and library.abi >= (1, 120)
        self.assertIs(library.can_decode_mpegh_downmix_eq(), enabled)
        with self.assertRaises(TypeError):
            library.mpegh_reader(bed=True, downmix_layout=2, downmix_eq=1)
        with self.assertRaises(ValueError):
            library.mpegh_reader(bed=True, downmix_eq=True)
        if not enabled:
            with self.assertRaises(ooa.CapabilityError) as missing:
                library.mpegh_reader(bed=True, downmix_layout=2, downmix_eq=True)
            self.assertEqual((missing.exception.feature, missing.exception.recognized),
                             ('mpegh_fd_downmix_eq', library.abi >= (1, 120)))

    def test_active_downmix_options(self):
        if not hasattr(library, 'can_decode_mpegh_active_downmix'):
            self.skipTest('older installed Python package')
        enabled = not args.disabled and library.abi >= (1, 124)
        self.assertIs(library.can_decode_mpegh_active_downmix(), enabled)
        with self.assertRaises(TypeError):
            library.mpegh_reader(bed=True, downmix_layout=2, active_downmix=1)
        with self.assertRaises(ValueError):
            library.mpegh_reader(bed=True, active_downmix=True)
        if not enabled:
            with self.assertRaises(ooa.CapabilityError) as missing:
                library.mpegh_reader(bed=True, downmix_layout=2, active_downmix=True)
            self.assertEqual((missing.exception.feature, missing.exception.recognized),
                             ('mpegh_fd_active_downmix', library.abi >= (1, 124)))


class MpeghHost(unittest.TestCase):
    def check_pcm(self, block, gains, previous=None):
        # Direct IMDCT of one signed unit coefficient per channel. The tail
        # comes from the preceding full AU, even if all its PCM was trimmed.
        def tone(n, k, gain):
            scale = math.copysign(2 ** ((abs(gain) - 100) / 4) / (32768 * N), gain)
            phase = math.pi / N * (n + 0.5 + N / 2) * (k + 0.5)
            return scale * math.cos(phase) * math.sin(math.pi / (2 * N) * (n + 0.5))

        self.assertEqual((block.sample_rate, block.channels, block.speakers), (RATE, 2, ('L', 'R')))
        self.assertEqual(block.frames, N - block.trim_start - block.trim_end)
        self.assertEqual((block.pcm.typecode, len(block.pcm)), ('f', 2 * block.frames))
        for i in range(block.frames):
            n = block.trim_start + i
            for ch, k in enumerate(BINS):
                value = tone(n, k, gains[ch])
                if previous:
                    value += tone(n + N, k, previous[ch])
                self.assertAlmostEqual(block.pcm[2*i + ch], value, delta=1e-6)

    def test_mhas_chunks_and_trim(self):
        trims = ((96, 0), (0, N), (0, 0), (0, 304))
        stream, ranges = trimmed_mhas(STEREO, map(frame, GAINS), trims)
        with library.mpegh_reader(epoch=2**64 - 1) as reader:
            blocks = list(reader.decode([stream]))
            reader.reset(epoch=reader.epoch)
            chunks = (stream[i:i+1] for i in range(len(stream)))
            self.assertEqual(list(reader.decode(chunks)), blocks)
            reader.reset()
            self.assertEqual(reader.epoch, 0)
        reader.close()
        with self.assertRaises(ooa.ClosedError):
            reader.finish()

        self.assertEqual(len(blocks), len(GAINS))
        clock = 0
        for i, block in enumerate(blocks):
            self.assertEqual((block.epoch, block.access_unit, block.start_sample), (2**64 - 1, i, clock))
            self.assertEqual((block.label, block.independent, block.preroll_count), (5, True, 0))
            self.assertEqual((block.source_byte_offset, block.source_bytes), ranges[i])
            self.assertEqual((block.trim_start, block.trim_end), trims[i])
            self.check_pcm(block, GAINS[i], GAINS[i - 1] if i else None)
            clock += block.frames

    def test_audio_preroll_and_seek(self):
        raw = [frame(g, preroll(ROLL_CONFIG) if i == 0 else '0') for i, g in enumerate(GAINS)]
        config = bytearray(ROLL_CONFIG)
        with library.mpegh_reader(input_mode='access_unit', raw_config=memoryview(config), epoch=11) as reader:
            config[:] = bytes(len(config))
            full = list(reader.decode(raw))
            reader.reset()
            # Start one AU before the target to restore overlap at AU 2.
            seek = list(reader.decode(raw[1:], preroll=1))
            self.assertEqual([b.pcm for b in seek], [b.pcm for b in full[2:]])
            self.assertEqual((seek[0].epoch, seek[0].access_unit, seek[0].start_sample), (12, 1, N))
            self.assertEqual(seek[0].source_byte_offset, len(raw[1]))
            reader.reset(epoch=11)
            self.assertEqual(list(reader.decode(raw)), full)

        self.assertEqual(len(full), len(raw))
        for i, block in enumerate(full):
            self.assertEqual((block.label, block.preroll_count, block.frames), (0, int(i == 0), N))
            self.assertEqual((block.access_unit, block.start_sample), (i, i*N))
            self.assertEqual((block.source_byte_offset, block.source_bytes), (sum(map(len, raw[:i])), len(raw[i])))
            self.check_pcm(block, GAINS[i], GAINS[i - 1] if i else PREROLL)

        # A MHAS-configured AU with no embedded config has the same overlap.
        first = frame(GAINS[0], preroll(b''))
        with library.mpegh_reader() as reader:
            block, = reader.decode([packet(1, ROLL_CONFIG) + packet(2, first)])
            self.assertEqual((block.preroll_count, block.pcm), (1, full[0].pcm))

    def test_dependent_frame_entry(self):
        # Even resetting both arithmetic contexts does not supply the prior overlap.
        seed, dependent, both_reset = (bytes.fromhex(HISTORY[i][0]) for i in (0, 1, -1))
        with library.mpegh_reader(input_mode='access_unit', raw_config=STEREO) as reader:
            def reject_entry(cold):
                with self.assertRaises(ooa.Error) as failed:
                    reader.push(cold)
                self.assertEqual(failed.exception.status_name, 'unsupported')
                d = failed.exception.diagnostic
                self.assertEqual((d['stage'], d['epoch'], d['access_unit'], d['byte']), ('base', reader.epoch, 0, 0))

            reject_entry(dependent)
            reader.reset()
            _, block = reader.push(seed)
            self.assertTrue(block.independent)
            if library.abi < (1, 64):
                with self.assertRaises(ooa.Error) as failed:
                    reader.push(dependent)
                self.assertEqual(failed.exception.status_name, 'unsupported')
            reader.reset()
            reject_entry(both_reset)

    def check_reference(self, block, expected, speakers=('L', 'R'), objects=0, *, delta=2e-8):
        channels = len(speakers) + objects
        frames = N - block.trim_start - block.trim_end
        self.assertEqual((block.sample_rate, block.channels, block.speakers), (RATE, channels, speakers))
        self.assertEqual((block.frames, len(block.pcm), len(expected)), (frames, channels*frames, frames))
        for n, sample in enumerate(expected):
            for ch, value in enumerate(sample):
                self.assertAlmostEqual(block.pcm[channels*n + ch], value, delta=delta)

    def check_sequence(self, raw, full, expected, discard):
        self.assertEqual(len(full), len(raw))
        self.assertEqual(len(expected), len(full) * N)
        for i, block in enumerate(full):
            independent = bool(raw[i][0] & 0x80)
            self.assertEqual((block.independent, block.access_unit, block.start_sample), (independent, i, i*N))
            self.check_reference(block, expected[i*N:(i+1)*N])

        # Trimming a whole AU must preserve its arithmetic and synthesis history.
        packets = [packet(2, au) for au in raw]
        packets.insert(discard, packet(17, (0x8000 + N).to_bytes(2, 'big')))
        stream = CFG + b''.join(packets)
        with library.mpegh_reader() as reader:
            trimmed = list(reader.decode(stream[i:i+1] for i in range(len(stream))))
        self.assertEqual(len(trimmed), len(full))
        clock = 0
        for i, block in enumerate(trimmed):
            self.assertEqual((block.access_unit, block.independent, block.start_sample), (i, full[i].independent, clock))
            if i == discard:
                self.assertEqual((block.frames, block.trim_end, len(block.pcm)), (0, N, 0))
            else:
                self.assertEqual(block.pcm, full[i].pcm)
                clock += N

    def test_dependent_pcm_and_full_trim(self):
        if library.abi < (1, 64):
            self.skipTest('dependent frames require ABI 1.64')
        raw = [bytes.fromhex(au) for au, _ in HISTORY]
        with library.mpegh_reader(input_mode='access_unit', raw_config=STEREO) as reader:
            full = list(reader.decode(raw))
            reader.reset(epoch=0)
            self.assertEqual(list(reader.decode(raw, preroll=2)), full[2:])
        self.check_sequence(raw, full, reference([bins for _, bins in HISTORY]), discard=1)

    def test_short_windows_and_seek(self):
        raw = mpegh_windows.FRAMES
        # AU 10 is an independent frame with eight short windows. Its successor
        # needs the short tail even when seeking directly to this entry.
        entry = 10
        with library.mpegh_reader(input_mode='access_unit', raw_config=STEREO) as reader:
            if library.abi < (1, 65):
                with self.assertRaises(ooa.Error) as failed:
                    reader.push(raw[entry])
                self.assertEqual(failed.exception.status_name, 'unsupported')
                return
            full = list(reader.decode(raw))
            reader.reset()
            seek = list(reader.decode(raw[entry:], preroll=1))
            self.assertEqual([b.pcm for b in seek], [b.pcm for b in full[entry+1:]])
            self.assertEqual((seek[0].epoch, seek[0].access_unit, seek[0].start_sample), (1, 1, N))
        # The first stop-start transition follows the fully trimmed short AU.
        self.check_sequence(raw, full, mpegh_windows.reference(), discard=7)

    def test_kbd_and_tns(self):
        raw = mpegh_tns.FRAMES
        # Independent entries isolate TNS on sine windows, KBD long-start
        # and short windows without TNS, and finally both tools together.
        with library.mpegh_reader(input_mode='access_unit', raw_config=STEREO) as reader:
            for entry in (0, 6, 10, 13):
                with self.subTest(entry=entry):
                    reader.reset()
                    if library.abi < (1, 66):
                        with self.assertRaises(ooa.Error) as failed:
                            reader.push(raw[entry])
                        self.assertEqual(failed.exception.status_name, 'unsupported')
                    else:
                        used, block = reader.push(raw[entry])
                        self.assertEqual((used, block.start_sample, block.independent), (len(raw[entry]), 0, True))
                        self.check_reference(block, mpegh_tns.reference([entry]))
            if library.abi < (1, 66):
                return
            reader.reset()
            full = list(reader.decode(raw))
            reader.reset()
            seek = list(reader.decode(raw[6:], preroll=1))
            self.assertEqual([b.pcm for b in seek], [b.pcm for b in full[7:]])
        # Keep the first short AU's filtered overlap even when it has no output.
        self.check_sequence(raw, full, mpegh_tns.reference(), discard=2)

    def test_separate_window_history(self):
        raw = mpegh_separate.FRAMES
        with library.mpegh_reader(input_mode='access_unit', raw_config=STEREO) as reader:
            if library.abi < (1, 69):
                with self.assertRaises(ooa.Error) as failed:
                    reader.push(raw[7])
                self.assertEqual(failed.exception.status_name, 'unsupported')
                return
            full = list(reader.decode(raw))
            # Independent entry has a different trailing slope on each side.
            # After one AU both overlaps and both arithmetic histories match.
            reader.reset()
            resumed = list(reader.decode(raw[7:], preroll=1))
            self.assertEqual([b.pcm for b in resumed], [b.pcm for b in full[8:]])
            self.assertEqual((resumed[0].epoch, resumed[0].access_unit, resumed[0].start_sample), (1, 1, N))
        # The common code immediately after this hidden AU needs two
        # different leading slopes and two different arithmetic lengths.
        self.check_sequence(raw, full, mpegh_separate.reference(), discard=3)

    def test_bed_opt_in(self):
        # Two single-channel elements still require opt-in, even in CICP 2.
        for layout in (2, 6):
            config = mpegh_bed.config(layout)
            with self.assertRaises(ooa.Error) as failed:
                library.mpegh_reader(input_mode='access_unit', raw_config=config)
            self.assertEqual(failed.exception.status_name, 'unsupported')
            with library.mpegh_reader() as reader, self.assertRaises(ooa.Error) as failed:
                reader.push(packet(1, config))
            self.assertEqual(failed.exception.status_name, 'unsupported')

        if 'mpegh_fd_bed' not in ooa.FEATURES:  # An older installed Python package.
            return
        with self.assertRaises(TypeError):
            library.mpegh_reader(bed='false')
        stereo = CFG + packet(2, frame(GAINS[0]))
        with library.mpegh_reader() as reader:
            block, = reader.decode([stereo])
        self.assertEqual((block.cicp_layout, block.cicp_speakers, block.speakers), (2, (0, 1), ('L', 'R')))
        if library.abi >= (1, 70):
            with library.mpegh_reader(bed=True) as reader:
                self.assertEqual(list(reader.decode([stereo])), [block])

    def test_bed_pcm_and_seek(self):
        if library.abi < (1, 70):
            self.skipTest('coded speaker beds require ABI 1.70')
        for layout, speakers in mpegh_bed.LAYOUTS.items():
            with self.subTest(layout=layout):
                raw = mpegh_bed.frames(layout)
                config = mpegh_bed.config(layout)
                with library.mpegh_reader(bed=True, input_mode='access_unit', raw_config=config) as reader:
                    blocks = list(reader.decode(raw * 2))
                    reader.reset()
                    # Seek to the second independent entry. Its successor needs
                    # arithmetic contexts and overlap for every coded element.
                    resumed, = reader.decode(raw, preroll=1)
                self.assertEqual(len(blocks), 4)
                self.assertEqual((resumed.epoch, resumed.access_unit, resumed.start_sample), (1, 1, N))
                self.assertEqual(resumed.pcm, blocks[3].pcm)
                self.assertEqual((resumed.cicp_layout, resumed.speakers), (layout, speakers))
                expected = mpegh_bed.reference(layout)
                for i, block in enumerate(blocks[:2]):
                    self.assertEqual((block.cicp_layout, block.independent, block.start_sample), (layout, i == 0, i*N))
                    self.check_reference(block, expected[i*N:(i+1)*N], speakers)

    def test_bed_downmix(self):
        if library.abi < (1, 108) or 'mpegh_fd_bed_downmix' not in ooa.FEATURES:
            self.skipTest('coded bed downmix requires ABI 1.108 and matching Python bindings')
        # Select by CICP layout, independent of the matrix ID. The 5.0
        # matrix drops LFE, the stereo matrix mixes all six cosines.
        five = (0, 1, 2, 4, 5)
        direct = dmx.matrix(FIVE_ONE, {(i, o): 0 for o, i in enumerate(five)}, outputs=five)
        bits = dmx.matrix(FIVE_ONE, ASYMMETRIC, **ASYMMETRIC_CODING)
        targets = [(4, 1, 5, [([0], direct)]), (9, 1, 2, [([0], bits)])]
        config = mpegh_bed.config(6, extensions=dmx.extensions((1, dmx.downmix_config(targets))))
        raw = mpegh_bed.frames(6)
        source = mpegh_bed.reference(6)
        expected = mix(source, dmx.linear(ASYMMETRIC, FIVE_ONE))
        options = dict(bed=True, input_mode='access_unit', raw_config=config)
        with library.mpegh_reader(**options) as reader:
            original, _ = reader.decode(raw)
        self.check_reference(original, source[:N], mpegh_bed.LAYOUTS[6])
        with library.mpegh_reader(downmix_layout=5, **options) as reader:
            surround, _ = reader.decode(raw)
        self.assertEqual((surround.cicp_layout, surround.cicp_speakers), (5, five))
        self.check_reference(surround, [row[:3] + row[4:] for row in source[:N]], mpegh_bed.LAYOUTS[5])
        with library.mpegh_reader(downmix_layout=2, **options) as reader:
            first, second = reader.decode(raw)
            reader.reset()
            resumed, = reader.decode(raw, preroll=1)
        self.assertEqual(resumed.pcm, second.pcm)
        for i, block in enumerate((first, second)):
            self.assertEqual((block.cicp_layout, block.cicp_speakers, block.bed_channels), (2, (0, 1), 2))
            self.assertEqual((block.access_unit, block.start_sample), (i, i*N))
            self.check_reference(block, expected[i*N:(i+1)*N])

        # A flat passive matrix still delivers immediately with either or both options.
        allowed = [{}]
        for flag in ('downmix_eq', 'active_downmix'):
            if getattr(library, 'can_decode_mpegh_' + flag, lambda: False)():
                allowed += [{**v, flag: True} for v in allowed]
        for flags in allowed[1:]:
            with library.mpegh_reader(downmix_layout=2, **flags, **options) as reader:
                self.assertEqual(reader.push(raw[0]), (len(raw[0]), first))
                self.assertEqual(reader.push(raw[1]), (len(raw[1]), second))
                self.assertIs(reader.finish(), ooa.END)

        with self.assertRaises(ooa.Error) as failed:
            library.mpegh_reader(downmix_layout=63, **options)
        self.assertEqual(failed.exception.status_name, 'unsupported')
        with library.mpegh_reader(bed=True, downmix_layout=2) as reader:
            with self.assertRaises(ooa.Error) as failed:
                reader.push(packet(1, mpegh_bed.config(6)))
            self.assertEqual(failed.exception.status_name, 'unsupported')
            reader.reset()
            stream = packet(1, config) + TRIM + packet(2, raw[0]) + packet(2, raw[1])
            trimmed, tail = reader.decode(stream[i:i+1] for i in range(len(stream)))
        self.assertEqual((trimmed.epoch, trimmed.trim_start, tail.start_sample), (1, 96, N - 96))
        self.assertEqual(trimmed.pcm, first.pcm[96*2:])
        self.assertEqual(tail.pcm, second.pcm)

    def test_group_matrix_history(self):
        if library.abi < (1, 127) or not hasattr(library, 'can_decode_mpegh_active_downmix'):
            self.skipTest('multiple channel groups require ABI 1.127 and active downmix bindings')
        # Every group has a front pair. Only the middle group's inputs
        # carry spectral EQ. One hop on either side of each AU is shared.
        for active in (False, True):
            cfg, units = dmx.grouped_eq(active=active, preroll=True)
            opts = dict(bed=True, downmix_layout=2, active_downmix=active, downmix_eq=True)
            with library.mpegh_reader(**opts, input_mode='access_unit', raw_config=cfg) as reader:
                self.assertIsNone(reader.push(units[0])[1])
                reader.reset()
                a, b = reader.decode(units)
                reader.reset()
                tail, = reader.decode(units, preroll=1)
            self.assertEqual((a.preroll_count, b.start_sample, b.cicp_speakers), (1, N, (0, 1)))
            self.assertEqual(tail.pcm, b.pcm)
            stream, offsets = trimmed_mhas(cfg, units, [(96, 0), (0, 79)])
            with library.mpegh_reader(**opts) as reader:
                first, second = reader.decode(stream[i:i+3] for i in range(0, len(stream), 3))
                self.assertEqual([(x.source_byte_offset, x.source_bytes) for x in (first, second)], offsets)
                self.assertEqual((first.pcm, second.pcm), (a.pcm[192:], b.pcm[:-158]))
                reader.reset()
                # A different programme must discard every group and delayed hop.
                direct = mpegh_bed.config(6, extensions=dmx.frequency_eq())
                frames = mpegh_bed.frames(6)
                fresh = packet(1, direct) + b''.join(packet(2, frame) for frame in frames)
                first, last = reader.decode([fresh])
                self.check_reference(first, dmx.frequency_output()[:N], delta=1e-6)
                self.check_reference(last, dmx.frequency_output()[N:], delta=1e-6)

    def test_active_downmix_clocks(self):
        if library.abi < (1, 124) or not hasattr(library, 'can_decode_mpegh_active_downmix'):
            self.skipTest('active downmix requires ABI 1.124 and matching Python bindings')
        cfg = mpegh_bed.config(6, extensions=dmx.frequency_eq(active=True))
        raw = mpegh_bed.frames(6) * 2
        options = dict(bed=True, downmix_layout=2, active_downmix=True, downmix_eq=True)
        with library.mpegh_reader(**options, input_mode='access_unit', raw_config=cfg) as reader:
            reader.push(raw[0])
            reader.push(raw[1])
            reader.reset(epoch=4)
            full = list(reader.decode(raw))
        self.assertEqual(len(full), 4)
        # Six distinct MDCT lines and frequency-dependent EQ. Sample 321
        # of each AU from a direct IMDCT and an independent STFT. Equal
        # spectra in AUs 1 and 3 have different energy histories.
        probes = [(0.008900332068, -0.004867220447), (-0.014290376562, -0.002299491508),
                  (0.020917013705, -0.002581395692), (-0.018710135548, -0.003896305513)]
        for block, expected in zip(full, probes):
            for channel, value in enumerate(expected):
                self.assertAlmostEqual(block.pcm[2*321 + channel], value, delta=1e-7)
        cuts = ((96, 0), (0, N), (0, 0), (0, 79))
        stream, offsets = trimmed_mhas(cfg, raw, cuts)
        with library.mpegh_reader(**options) as reader:
            blocks = list(reader.decode(stream[i:i+7] for i in range(0, len(stream), 7)))
        self.assertEqual(len(blocks), len(cuts))
        start = 0
        for i, (block, (head, tail)) in enumerate(zip(blocks, cuts)):
            self.assertEqual((block.source_byte_offset, block.source_bytes), offsets[i])
            self.assertEqual((block.access_unit, block.start_sample, block.frames), (i, start, N-head-tail))
            self.assertEqual(block.pcm, full[i].pcm[2*head:2*(N-tail)])
            start += block.frames

    def test_downmix_eq_raw(self):
        if library.abi < (1, 120) or not hasattr(library, 'can_decode_mpegh_downmix_eq'):
            self.skipTest('frequency-dependent downmix requires ABI 1.120 and matching Python bindings')
        extensions = dmx.frequency_eq()
        config = mpegh_bed.config(6, extensions=extensions)
        options = dict(bed=True, input_mode='access_unit', downmix_layout=2)
        with self.assertRaises(ooa.Error) as failed:
            library.mpegh_reader(raw_config=config, **options)
        self.assertEqual(failed.exception.status_name, 'unsupported')

        for embedded in (False, True):
            with self.subTest(embedded=embedded):
                raw = track(6, True, extensions=extensions)[0] if embedded else mpegh_bed.frames(6)
                cfg = mpegh_bed.config(6, preroll=embedded, extensions=extensions)
                with library.mpegh_reader(raw_config=cfg, downmix_eq=True, **options) as reader:
                    # Reset discards the pending output and both synthesis histories.
                    self.assertEqual(reader.push(raw[0]), (len(raw[0]), None))
                    reader.reset(epoch=17)
                    self.assertEqual(reader.push(raw[0]), (len(raw[0]), None))
                    used, first = reader.push(raw[1])
                    self.assertEqual(used, len(raw[1]))
                    second = reader.finish()
                    self.assertIs(reader.finish(), ooa.END)
                    reader.reset(epoch=17)
                    self.assertEqual(list(reader.decode(raw, preroll=1)), [second])
                expected = dmx.frequency_output(preroll=embedded)
                for i, block in enumerate((first, second)):
                    self.assertEqual((block.epoch, block.access_unit, block.start_sample), (17, i, i*N))
                    self.assertEqual((block.source_byte_offset, block.source_bytes),
                                     (sum(map(len, raw[:i])), len(raw[i])))
                    self.assertEqual((block.independent, block.preroll_count), (i == 0, int(embedded and i == 0)))
                    self.assertEqual((block.cicp_layout, block.cicp_speakers), (2, (0, 1)))
                    self.check_reference(block, expected[i*N:(i+1)*N], delta=1e-6)

    def test_downmix_eq_mhas(self):
        if library.abi < (1, 120) or not hasattr(library, 'can_decode_mpegh_downmix_eq'):
            self.skipTest('frequency-dependent downmix requires ABI 1.120 and matching Python bindings')
        cfg = mpegh_bed.config(6, extensions=dmx.frequency_eq())
        raw = mpegh_bed.frames(6)
        # The fully trimmed second AU still supplies history for the next one.
        trims = ((96, 0), (0, N), (0, 0), (0, 79))
        stream, ranges = trimmed_mhas(cfg, raw*2, trims)
        with library.mpegh_reader(bed=True, downmix_layout=2, downmix_eq=True) as reader:
            blocks = list(reader.decode(stream[i:i+1] for i in range(len(stream))))
            reader.reset(epoch=0)
            self.assertEqual(list(reader.decode([stream])), blocks)
            # Truncation describes the unfinished packet, even with pending output.
            reader.reset()
            with self.assertRaises(ooa.Error) as failed:
                list(reader.decode([stream[:-1]]))
            self.assertEqual(failed.exception.status_name, 'truncated')
            d = failed.exception.diagnostic
            self.assertEqual((d['byte'], d['access_unit'], d['sample']), (ranges[3][0], 3, 2*N-96))
            reader.reset()
            single, = reader.decode([packet(1, cfg) + packet(2, raw[0])])

        self.assertEqual(len(blocks), len(trims))
        expected = dmx.frequency_output(units=len(trims))
        clock = 0
        for i, block in enumerate(blocks):
            left, right = trims[i]
            self.assertEqual((block.access_unit, block.label, block.independent), (i, 5, i % 2 == 0))
            self.assertEqual((block.source_byte_offset, block.source_bytes), ranges[i])
            self.assertEqual((block.start_sample, block.trim_start, block.trim_end), (clock, left, right))
            self.check_reference(block, expected[i*N+left:(i+1)*N-right], delta=1e-6)
            clock += block.frames
        self.check_reference(single, dmx.frequency_output(units=1), delta=1e-6)

    def test_22_2_matrix_input(self):
        if not library.capabilities().get('mpegh_fd_bed_downmix'):
            self.skipTest('requires coded bed downmix')
        src = mpegh_explicit.CICP_13
        # Unequal LFE gains. The co-located lower pair feeds L/R at unity.
        gains = {(3, 3): -3, (9, 3): -6, (21, 2): 0, (22, 0): 0, (23, 1): 0}
        matrix = dmx.matrix(src, gains, outputs=FIVE_ONE, template=template_22_2(6),
                            symmetric=(True, True, False, True))
        ext = dmx.extensions((1, dmx.downmix_config([(9, 1, 6, [([0], matrix)])])))
        config = mpegh_explicit.config(src, preset=13, level=14, extensions=ext)
        options = dict(bed=True, input_mode='access_unit', raw_config=config)
        if library.abi < (1, 111):
            # ABI 1.108 added passive matrices for smaller source beds.
            for target in (None, 6):
                with self.subTest(target=target), self.assertRaises(ooa.Error) as failed:
                    library.mpegh_reader(downmix_layout=target, **options)
                self.assertEqual(failed.exception.status_name, 'unsupported')
            return

        source = mpegh_explicit.reference(src)
        if hasattr(ooa, 'MPEGH_FD_BED_22_2'):
            # Keep the original bed when the caller leaves the target unset.
            with library.mpegh_reader(**options) as reader:
                direct = list(reader.decode(mpegh_explicit.au(src, i) for i in (0, 1)))
            self.assertEqual(len(direct), 2)
            for i, block in enumerate(direct):
                self.assertEqual((block.cicp_layout, block.cicp_speakers), (13, src))
                self.check_reference(block, source[i*N:(i+1)*N], mpegh_explicit.SPEAKERS_13)
        else:
            with self.assertRaises(ooa.Error) as failed:
                library.mpegh_reader(**options)
            self.assertEqual(failed.exception.status_name, 'unsupported')

        with library.mpegh_reader(downmix_layout=6, **options) as reader:
            blocks = list(reader.decode(mpegh_explicit.au(src, i) for i in (0, 1)))
        self.assertEqual(len(blocks), 2)
        rows = [(x[22], x[23], x[21], x[3]*10**(-3/20) + x[9]*10**(-6/20), 0., 0.)
                for x in source]
        for i, block in enumerate(blocks):
            self.assertEqual((block.cicp_layout, block.cicp_speakers, block.bed_channels), (6, FIVE_ONE, 6))
            self.check_reference(block, rows[i*N:(i+1)*N], mpegh_bed.LAYOUTS[6])

        if library.abi >= (1, 130) and hasattr(ooa, 'MPEGH_FD_MAE'):
            from fixtures import mpegh_mae as mae
            # Muting Bfr (source 23) leaves its co-located LFE3 active.
            scene = mae.scene([mae.group(1, range(23), contiguous=True), mae.group(2, (23,), on=False)],
                              maximum=23)
            data = packet(1, config) + packet(3, scene) + packet(2, mpegh_explicit.au(src, 0))
            with library.mpegh_reader(bed=True, mae=True, downmix_layout=6) as reader:
                muted, = reader.decode([data])
                self.assertEqual(reader.interaction().groups[1].signal_indices, (23,))
            self.check_reference(muted, [(row[0], 0., *row[2:]) for row in rows[:N]], mpegh_bed.LAYOUTS[6])

        # Moving the second dedicated LFE to the lower left full-band
        # slot is an invalid assignment even though both share an angle.
        swapped = list(src)
        swapped[9], swapped[22] = swapped[22], swapped[9]
        for layout, level in ((src, 13), (swapped, 14)):
            options['raw_config'] = mpegh_explicit.config(layout, preset=13, level=level, extensions=ext)
            with self.assertRaises(ooa.Error) as failed:
                library.mpegh_reader(downmix_layout=6, **options)
            self.assertEqual(failed.exception.status_name, 'unsupported')

    def test_22_2_bed_scene(self):
        if library.abi < (1, 111) or not hasattr(ooa, 'MPEGH_FD_BED_22_2'):
            self.skipTest('requires direct CICP 13 output')
        src = mpegh_explicit.CICP_13
        config = mpegh_explicit.config(src, preset=13, level=14)
        stream = packet(1, config) + TRIM + packet(2, mpegh_explicit.au(src, 0))
        with library.mpegh_reader(bed=True) as reader:
            block, = reader.decode(stream[i:i+7] for i in range(0, len(stream), 7))
        self.assertEqual(block.frames, N-96)
        self.check_22_2_scene(block, src)

    def test_indexed_22_2(self):
        if library.abi < (1, 113) or not hasattr(ooa, 'MPEGH_FD_BED_22_2'):
            self.skipTest('indexed 22.2 requires ABI 1.113 and a 22.2 reader')
        # Right-first pairs at the same angles carry full-band and LFE
        # signals. Both precede the upper front pair and the remaining bed.
        pairs = (28, 27, 36, 26, 33, 32)
        rest = tuple(i for i in reversed(mpegh_explicit.CICP_13) if i not in pairs)
        src = pairs + rest
        mirrored = mpegh_explicit.flexible((28, True), (36, True), (33, True),
                                           *((i, False) for i in rest))
        labels = dict(zip(mpegh_explicit.CICP_13, mpegh_explicit.SPEAKERS_13))
        names = tuple(labels[i] for i in src)
        gains = {(1, 0): 0, (0, 1): 0, (3, 3): -3, (2, 3): -6, (5, 4): 0, (4, 5): 0}
        matrix = dmx.matrix(src, gains, outputs=FIVE_ONE, symmetric=(True, True, False, True))
        ext = dmx.extensions((1, dmx.downmix_config([(9, 1, 6, [([0], matrix)])])))
        config = mpegh_explicit.config(src, level=14, layout=mirrored, extensions=ext)
        raw = tuple(mpegh_explicit.au(src, i) for i in (0, 1))
        source = mpegh_explicit.reference(src)
        with library.mpegh_reader(bed=True) as reader:
            indexed = packet(1, mpegh_explicit.config(src, level=14)) + packet(2, raw[0])
            first, = reader.decode([indexed])
            reader.reset()
            stream = packet(1, config) + b''.join(packet(2, au) for au in raw)
            blocks = list(reader.decode(stream[i:i+7] for i in range(0, len(stream), 7)))
        self.assertEqual((first.epoch, first.cicp_layout, first.cicp_speakers, first.speakers), (0, 0, src, names))
        self.assertEqual(len(blocks), 2)
        self.assertEqual(first.pcm, blocks[0].pcm)
        for i, block in enumerate(blocks):
            self.assertEqual((block.epoch, block.cicp_layout, block.cicp_speakers, block.start_sample), (1, 0, src, i*N))
            self.check_reference(block, source[i*N:(i+1)*N], names)
        self.check_22_2_scene(first, src)

        with library.mpegh_reader(bed=True, downmix_layout=6, input_mode='access_unit', raw_config=config) as reader:
            downmixed = list(reader.decode(raw))
        self.assertEqual(len(downmixed), 2)
        rows = [(x[1], x[0], 0., x[3]*10**(-3/20) + x[2]*10**(-6/20), x[5], x[4]) for x in source]
        for i, block in enumerate(downmixed):
            self.assertEqual((block.cicp_layout, block.cicp_speakers), (6, FIVE_ONE))
            self.check_reference(block, rows[i*N:(i+1)*N], mpegh_bed.LAYOUTS[6])

        # The group reverses just the lower front pair. The index set,
        # element types and LFE slots still match the reference layout.
        swapped = (27, 28, *src[2:])
        bad = mpegh_explicit.config(swapped, level=14, group=mirrored, extensions=ext)
        for target in (None, 6):
            with self.subTest(target=target), self.assertRaises(ooa.Error) as failed:
                library.mpegh_reader(bed=True, downmix_layout=target, input_mode='access_unit', raw_config=bad)
            self.assertEqual(failed.exception.status_name, 'unsupported')

    def check_22_2_scene(self, block, src):
        scene = block.scene()
        bed, = scene.elements
        self.assertEqual((block.bed_channels, scene.sample_count), (24, block.frames))
        self.assertEqual(bed.signal_ids, tuple(i+1 for i in src))
        self.assertEqual(scene.planes, tuple(block.pcm[i::24] for i in range(24)))
        # LFE2 and LFE3 share positions with the two lower full-band
        # channels. The two pairs must retain distinct identities.
        channels = {s.name: (signal_id-1, s.position) for s, signal_id in zip(bed.speakers, bed.signal_ids)}
        for name, index, azimuth, elevation in (
                ('lfe', 26, 45, -15), ('lfe2', 36, -45, -15),
                ('bottom_front_centre', 29, 0, -15), ('bottom_front_left', 27, 45, -15),
                ('bottom_front_right', 28, -45, -15), ('top_front_left', 32, 45, 35),
                ('top_front_right', 33, -45, 35)):
            self.assertEqual(channels[name], (index, (azimuth, elevation, 1.)))
        if not library.capabilities()['scene_render']:
            return
        with library.renderer('9.1.6', sample_rate=RATE) as renderer:
            with self.assertRaises(ooa.Error) as missing:
                renderer.process(scene)
            self.assertEqual(missing.exception.status_name, 'unsupported')
        with library.renderer('9.1.6', sample_rate=RATE, adapt_bed=True) as renderer:
            out = renderer.process(scene)
        # The single LFE receives both low-frequency feeds at unity.
        # At ±45° the bottom pair splits equally between front and wide.
        ordered = (scene.planes[src.index(index)] for index in mpegh_explicit.CICP_13)
        for i, x in enumerate(zip(*ordered)):
            left, right = x[22]/math.sqrt(2), x[23]/math.sqrt(2)
            for ch, expected in ((0, x[6]+left), (1, x[7]+right), (2, x[2]+x[21]), (3, x[3]+x[9]),
                                 (8, x[0]+left), (9, x[1]+right)):
                self.assertAlmostEqual(out.planes[ch][i], expected, delta=1e-7)

    def test_downmixed_bed_scene(self):
        capabilities = library.capabilities()
        if not capabilities.get('mpegh_fd_bed_downmix') or not capabilities['scene_render']:
            self.skipTest('requires coded bed downmix and scene rendering')
        # Right-first mirror pair at ±31°, angular LFE, two rear height
        # pairs. The target uses ±30° fronts and a single ±135° rear height pair.
        layout = mpegh_explicit.flexible(((-31, 6), True), (2, False), ((0, -15, True), False),
                                         (8, True), (13, True), (17, True), (20, True), (30, True), precise=True)
        src = (1, 0, *SEVEN_ONE_FOUR[2:], 30, 31)
        gains = {(i, i): 0 for i in range(2, 12)}
        gains.update({(0, 1): 0, (1, 0): 0, (12, 10): -6, (13, 11): -6})
        bits = dmx.matrix(src, gains, outputs=SEVEN_ONE_FOUR)
        ext = dmx.extensions((1, dmx.downmix_config([(7, 1, 19, [([0], bits)])])))
        cfg = mpegh_explicit.config(src, layout=layout, extensions=ext)
        with library.mpegh_reader(bed=True, downmix_layout=19, input_mode='access_unit', raw_config=cfg) as reader:
            blocks = list(reader.decode(mpegh_explicit.au(src, i) for i in range(2)))
        self.assertEqual(len(blocks), 2)
        expected = iter(mpegh_explicit.reference(src))
        attenuation = 10 ** (-6 / 20)
        with library.renderer('7.1.4', sample_rate=RATE) as renderer:
            for block in blocks:
                scene = block.scene()
                self.assertEqual(block.cicp_speakers, SEVEN_ONE_FOUR)
                self.assertEqual(scene.elements[0].speakers[0].position, (30, 0, 1.))
                self.assertEqual(scene.elements[0].speakers[10].position, (135, 35, 1.))
                out = renderer.process(scene)
                self.assertEqual((out.start_sample, out.sample_count, out.delay_samples), (block.start_sample, N, 0))
                for n in range(N):
                    x = next(expected)
                    # Renderer ports put sides before rears.
                    row = (x[1], x[0], *x[2:4], *x[6:8], *x[4:6], *x[8:10],
                           x[10] + x[12] * attenuation, x[11] + x[13] * attenuation)
                    for ch, value in enumerate(row):
                        self.assertAlmostEqual(out.planes[ch][n], value, delta=2e-8)

    def test_bed_trim_and_layout_reset(self):
        if library.abi < (1, 70):
            self.skipTest('coded speaker beds require ABI 1.70')
        first, second = (packet(2, au) for au in mpegh_bed.frames(19))
        config = packet(1, mpegh_bed.config(19))
        stream = config + packet(17, (0x8000 + N).to_bytes(2, 'big')) + first + TRIM + second
        with library.mpegh_reader(bed=True) as reader:
            _, full = reader.decode([config + first + second])
            reader.reset()
            hidden, trimmed = reader.decode(stream[i:i+1] for i in range(len(stream)))
            reader.reset()
            mono, = reader.decode([packet(1, mpegh_bed.config(1)) + packet(2, mpegh_bed.frames(1)[0])])
        self.assertEqual((mono.epoch, mono.cicp_layout, mono.cicp_speakers, mono.speakers), (2, 1, (2,), ('C',)))
        for block in (hidden, trimmed):
            self.assertEqual((block.cicp_layout, block.speakers, block.channels), (19, mpegh_bed.LAYOUTS[19], 12))
            self.assertEqual(block.cicp_speakers, (0, 1, 2, 3, 8, 9, 13, 14, 17, 18, 20, 21))
            self.assertEqual((block.epoch, block.start_sample), (1, 0))
        self.assertEqual((hidden.frames, hidden.trim_end, len(hidden.pcm)), (0, N, 0))
        self.assertEqual((trimmed.frames, trimmed.trim_start, trimmed.source_byte_offset),
                         (N - 96, 96, len(stream) - len(second)))
        self.assertEqual(trimmed.pcm, full.pcm[96*full.channels:])

    def test_explicit_bed_order(self):
        if library.abi < (1, 70):
            self.skipTest('coded speaker beds require ABI 1.70')
        config, raw = mpegh_explicit.CONFIG, mpegh_explicit.FRAMES
        with library.mpegh_reader(bed=True, input_mode='access_unit', raw_config=config) as reader:
            full = list(reader.decode(raw))
        stream = packet(1, config) + b''.join(packet(2, au) for au in raw)
        with library.mpegh_reader(bed=True) as reader:
            resumed, = reader.decode([stream], preroll=1)
            reader.reset()
            # A new list can retain the same role names (Tbl/Tbr) at different positions.
            indices = (19, 22, 25, 30, 31)
            top, = reader.decode([packet(1, mpegh_explicit.config(indices)) + packet(2, mpegh_explicit.au(indices, 0))])
        self.assertEqual(top.cicp_speakers, indices)
        self.assertEqual(top.speakers, ('Tfc', 'Tbc', 'TC', 'Tbl', 'Tbr'))
        self.assertEqual(len(full), 2)
        self.assertEqual(resumed.pcm, full[1].pcm)
        for block in (*full, resumed):
            self.assertEqual((block.cicp_layout, block.cicp_speakers), (0, mpegh_explicit.INDICES))
        self.assertEqual(resumed.speakers, mpegh_explicit.SPEAKERS)
        expected = mpegh_explicit.reference()
        for i, block in enumerate(full):
            self.check_reference(block, expected[i*N:(i+1)*N], mpegh_explicit.SPEAKERS)

    def test_bed_scene_routing(self):
        if library.abi < (1, 70) or not library.capabilities()['scene_render']:
            self.skipTest('requires MPEG-H beds and the scene renderer')
        # The coded 7.1.4 and 9.1.6 sequences have rears before sides.
        # 9.1.6 also carries top rear before top side.
        for cicp, target, slots in (
                (2, '2.0', range(2)), (6, '5.1', range(6)), (12, '7.1', range(8)), (16, '5.1.4', range(10)),
                (19, '7.1.4', (0, 1, 2, 3, 6, 7, 4, 5, 8, 9, 10, 11)),
                (0, '9.1.6', (0, 1, 2, 3, 6, 7, 4, 5, 8, 9, 10, 11, 14, 15, 12, 13))):
            with self.subTest(layout=target):
                cfg = mpegh_bed.config(cicp) if cicp else mpegh_explicit.CONFIG
                aus = mpegh_bed.frames(cicp) if cicp else mpegh_explicit.FRAMES
                with library.mpegh_reader(bed=True, epoch=3) as reader:
                    raw = packet(1, cfg) + TRIM + b''.join(packet(2, au) for au in aus)
                    blocks = list(reader.decode([raw]))
                    reader.reset()
                    hidden, = reader.decode([packet(1, cfg) + packet(17, b'\xa4\x00') + packet(2, aus[0])])
                    self.assertIsNone(hidden.scene())
                with library.renderer(target, sample_rate=RATE, epoch=3) as renderer:
                    self.assertEqual([b.start_sample for b in blocks], [0, N - 96])
                    for block in blocks:
                        scene = block.scene()
                        expected = tuple(block.pcm[i::block.channels] for i in slots)
                        self.assertEqual((scene.epoch, scene.sample_count), (3, block.frames))
                        if cicp in (16, 19):
                            pos = scene.elements[0].speakers[-2].position
                            self.assertEqual(pos, (110 if cicp == 16 else 135, 35, 1.))
                        for i in range(len(block.pcm)):
                            block.pcm[i] = 0
                        out = renderer.process(scene)
                        self.assertEqual((out.start_sample, out.delay_samples), (block.start_sample, 0))
                        self.assertEqual(tuple(out.planes), expected)

    def test_object_opt_in(self):
        # A stereo reference layout does not turn the two objects into a coded pair.
        cases = [(oam.config(), {})]
        if library.abi >= (1, 70) and 'mpegh_fd_bed' in ooa.FEATURES:
            cases.append((oam.config(True), dict(bed=True)))
        if library.abi >= (1, 71) and 'mpegh_fd_objects' in ooa.FEATURES:
            cases.append((STEREO, dict(objects=True)))
            cases.append((oam.config(last=True), dict(objects=True)))
        for config, mode in cases:
            with self.assertRaises(ooa.Error) as failed:
                library.mpegh_reader(input_mode='access_unit', raw_config=config, **mode)
            self.assertEqual(failed.exception.status_name, 'unsupported')
        if 'mpegh_fd_objects' in ooa.FEATURES:
            with self.assertRaises(TypeError):
                library.mpegh_reader(objects='false')
            with self.assertRaises(ValueError):
                library.mpegh_reader(objects=True, bed=True)

    def require_objects(self):
        if library.abi < (1, 71) or 'mpegh_fd_objects' not in ooa.FEATURES:
            self.skipTest('MPEG-H objects require ABI 1.71')

    def check_object_updates(self, block, bed_channels, states, ends=(512, N)):
        # Time-major pairs, each addressed by its actual interleaved PCM slot.
        order = [(bed_channels + j, begin, end) for begin, end in zip((0, *ends), ends) for j in (0, 1)]
        updates = block.object_updates
        self.assertEqual([(u.signal_index, u.begin_sample, u.end_sample) for u in updates], order)
        for i, update in enumerate(updates):
            step, obj = divmod(i, 2)
            for point, state in ((update.first, states[step]), (update.last, states[step+1])):
                az, el, radius, gain = state[obj]
                self.assertEqual((point.azimuth, point.elevation), (1.5*az, 3*el))
                self.assertAlmostEqual(point.radius, 2**(radius/3)/2)
                self.assertAlmostEqual(point.gain, 10**((gain - 32)/40))

    def test_object_signals_updates_and_seek(self):
        self.require_objects()
        for bed in (False, True):
            with self.subTest(bed=bed):
                config, raw = oam.config(bed), oam.frames(bed)
                with library.mpegh_reader(objects=True, input_mode='access_unit', raw_config=config) as reader:
                    first, second = reader.decode(raw)
                    reader.reset()
                    resumed, = reader.decode(raw, preroll=1)
                self.assertEqual((resumed.epoch, resumed.access_unit, resumed.start_sample), (1, 1, N))
                self.assertEqual((resumed.object_updates, resumed.pcm), (second.object_updates, second.pcm))

                dry = oam.reference(bed)
                count = 2 if bed else 0
                states = (oam.START, oam.START, oam.MIDDLE, oam.MOVED, oam.END)
                for i, block in enumerate((first, second)):
                    self.assertEqual((block.bed_channels, block.object_count), (count, 2))
                    self.assertEqual((block.cicp_layout, block.cicp_speakers), (2, (0, 1)) if bed else (0, ()))
                    self.check_reference(block, dry[i*N:(i+1)*N], ('L', 'R') if bed else (), objects=2)
                    scene = block.scene()
                    self.assertEqual([e.kind for e in scene.elements], ['direct_speakers'] * bed + ['object'] * 2)
                    self.check_object_updates(block, count, states[2*i:2*i+3])
                    for j, obj in enumerate(scene.elements[-2:]):
                        slot = count + j
                        self.assertEqual(obj.signal_ids, (scene.signal_ids[slot],))
                        self.assertEqual(scene.plane(obj.signal_ids[0]), block.pcm[slot::block.channels])

    def test_zero_frame_object_preroll(self):
        self.require_objects()
        cfg = oam.config(True, preroll=True)
        first, update = oam.metadata()
        previous = oam.au(0, first, True, roll='0')
        second = oam.au(1, update, True, roll='0')
        cold = oam.reference(True)[:N]
        live = oam.reference(True, preroll=True)
        for embedded in (b'', cfg):
            with self.subTest(config_bytes=len(embedded)), library.mpegh_reader(
                    objects=True, input_mode='access_unit', raw_config=cfg) as reader:
                entry = oam.au(0, first, True, roll=roll_extension(embedded, prior=None))
                a, = reader.decode([entry])
                reader.reset()
                # Play into the same access point from an unmarked AU.
                # Its first ramp now inherits the preceding target.
                _, b, c = reader.decode([previous, entry, second])
                for i, block in enumerate((a, b, c)):
                    self.assertEqual((block.preroll_count, block.start_sample), (0, i*N))
                self.check_reference(a, cold, objects=2)
                self.check_reference(b, live[:N], objects=2)
                self.check_reference(c, live[N:], objects=2)
                self.check_object_updates(a, 2, (oam.START, oam.START, oam.MIDDLE))
                self.check_object_updates(b, 2, (oam.MIDDLE, oam.START, oam.MIDDLE))
                self.check_object_updates(c, 2, (oam.MIDDLE, oam.MOVED, oam.END))

    def test_preroll_can_restate_differential_motion(self):
        self.require_objects()
        if library.abi < (1, 125):
            self.skipTest('preroll OAM reuse requires ABI 1.125')
        config = oam.config(preroll=True, step=256)
        seed, change = oam.metadata(256)
        live = [oam.au(0, seed, roll='0'), oam.au(1, change, roll='0')]
        # The live AU uses delta and absolute updates. The hidden AU
        # sends the same two targets as intra, over different spectra.
        a, b = oam.intra(oam.MOVED), oam.intra(oam.END)
        restated = align('1' + a + '001' + b)
        shifted = align('01' + a + '01' + b)

        def entry(embedded, main=None):
            return oam.au(0, main, roll=oam.roll(oam.au(0, embedded, roll='0')))

        with library.mpegh_reader(objects=True, input_mode='access_unit', raw_config=config) as reader:
            _, prior, actual = reader.decode([*live, entry(restated)])
            self.assertEqual(actual.object_updates[0].first, prior.object_updates[-2].last)
            self.check_object_updates(actual, 0, (oam.END, oam.MOVED, oam.END), (256, N))
            reader.reset()
            _, _, explicit = reader.decode([*live, entry(restated, restated)])
            self.assertEqual(actual.pcm, explicit.pcm)
            reader.reset()
            cold, = reader.decode([entry(restated)])
            self.assertEqual(actual.object_updates, cold.object_updates)
            self.assertNotEqual(actual.pcm, cold.pcm)
            reader.reset()
            with self.assertRaises(ooa.Error) as failed:
                list(reader.decode([*live, entry(shifted)]))
            self.assertEqual(failed.exception.status_name, 'unsupported')
            self.assertEqual(failed.exception.diagnostic['access_unit'], 2)

    def check_object_mix(self, out, dry, au, bed, head, tail, pair):
        for n in range(head, N-tail):
            # The two 512-sample ramps reach their targets at 511 and 1023.
            t = (n % 512 + 1) / 512
            swapped = 1 - t if n < 512 else t
            x_right = 1. if au == 0 and n < 512 else 10**(-12/20)
            sample = dry[au*N + n]
            x, y = sample[-2:]
            expected = [0.] * len(out.planes)
            if bed:
                expected[:2] = sample[:2]
            expected[0] += (1-swapped)*x
            expected[1] += (1-swapped)*y*10**(-6/20)
            expected[pair] += swapped*y
            expected[pair+1] += swapped*x*x_right
            for ch, value in enumerate(expected):
                self.assertAlmostEqual(out.planes[ch][n-head], value, delta=5e-8)

    def test_object_render_preroll_and_trim(self):
        self.require_objects()
        if not library.capabilities()['scene_render']:
            self.skipTest('requires the scene renderer')
        # A routes X front left and Y front right at -6 dB. B swaps the
        # signals on the selected pair at -12 and 0 dB respectively.
        # The hidden AU ends there at unity. Radius changes leave point gains intact.
        a = ((20, 0, 0, 32), (-20, 0, 6, 20))
        # OAM angle codes and first output slot of the pair. Slots 6/7 are
        # rear (±135°, 0°) in 7.1 and top front (±30°, 30°) in 5.1.4.
        for target, channels, bed, trims, az, el, pair in (
                ('2.0', 2, False, (0, 0), 20, 0, 0), ('5.1', 6, True, (-192, 96), 20, 0, 0),
                ('7.1', 8, True, (-N, 96), 90, 0, 6), ('5.1.4', 10, False, (613, -73), 20, 10, 6)):
            with self.subTest(target=target):
                b = ((-az, el, 6, 8), (az, el, 0, 32))
                hidden = ((-az, el, 3, 32), (az, el, 3, 32))
                payload = align('1' + oam.intra(a) + '1' + oam.intra(b))
                previous = align('1' + oam.intra(a) + '1' + oam.intra(hidden))
                prior = oam.au(0, previous, bed, roll='0')
                raw = (oam.au(0, payload, bed, roll=oam.roll(prior)), oam.au(1, payload, bed, roll='0'))
                stream = packet(1, oam.config(bed, preroll=True))
                for trim, au in zip(trims, raw):
                    if trim:
                        value = (0xa000 if trim > 0 else 0x8000) + abs(trim)
                        stream += packet(17, value.to_bytes(2, 'big'))
                    stream += packet(2, au)
                with library.mpegh_reader(objects=True, epoch=7) as reader:
                    blocks = list(reader.decode(stream[i:i+1] for i in range(len(stream))))
                self.assertEqual([block.preroll_count for block in blocks], [1, 0])
                dry = oam.reference(bed, preroll=True)
                clock = 0
                with library.renderer(target, sample_rate=RATE, epoch=7) as renderer:
                    for i, block in enumerate(blocks):
                        head, tail = max(0, trims[i]), max(0, -trims[i])
                        self.assertEqual((block.trim_start, block.trim_end, block.frames), (head, tail, N-head-tail))
                        self.check_object_updates(block, 2 if bed else 0, (b if i else hidden, a, b))
                        scene = block.scene()
                        if not block.frames:
                            self.assertIsNone(scene)
                            continue
                        self.assertEqual((scene.start_sample, scene.sample_count), (clock, block.frames))
                        self.assertEqual({u.kind for u in scene.updates}, {'adm_polar'})
                        out = renderer.process(scene)
                        self.assertEqual((out.start_sample, out.delay_samples, len(out.planes)), (clock, 0, channels))
                        self.check_object_mix(out, dry, i, bed, head, tail, pair)
                        clock += block.frames

    def test_earcon_object_clock(self):
        if library.abi < (1, 113):
            self.skipTest('MHAS earcons require ABI 1.113')
        from mpegh_fd_cli import EARCON_INFO, EARCON_CONFIG, EARCON_LAST, earcon_pcm

        # Main label 16 carries two objects over a CPE and one hidden AU.
        # The first PCMDATA uses an escaped payload length. On the second
        # AU, a main trim and the earcon's end marker both precede PCM.
        config = SYNC + packet(1, oam.config(True, preroll=True), 16)
        first, second = (packet(2, raw, 16) for raw in oam.frames(True, preroll=True))
        head = config + packet(17, b'\xa0\x25', 16) + EARCON_INFO + EARCON_CONFIG + earcon_pcm(N-37)
        tail = EARCON_INFO + packet(17, b'\x80\x35', 16) + EARCON_CONFIG + EARCON_LAST + earcon_pcm(7, 44)
        stream = head + first + tail + second
        with library.mpegh_reader(objects=True, epoch=19) as reader:
            a, b = reader.decode([stream])
            self.assertIs(reader.finish(), ooa.END)
            reader.reset(epoch=19)
            self.assertEqual(list(reader.decode(stream[i:i+1] for i in range(len(stream)))), [a, b])
        self.assertEqual((a.label, b.label, a.preroll_count, b.preroll_count), (16, 16, 1, 0))
        self.assertEqual((a.source_byte_offset, a.source_bytes), (len(head), len(first)))
        self.assertEqual((b.source_byte_offset, b.source_bytes), (len(head+first+tail), len(second)))
        self.assertEqual((a.access_unit, a.start_sample, a.trim_start, a.frames), (0, 0, 37, N-37))
        self.assertEqual((b.access_unit, b.start_sample, b.trim_end, b.frames), (1, N-37, 53, N-53))
        self.check_object_updates(a, 2, (oam.START, oam.START, oam.MIDDLE))
        self.check_object_updates(b, 2, (oam.MIDDLE, oam.MOVED, oam.END))
        dry = oam.reference(True, preroll=True)[37:-53]
        pcm = a.pcm + b.pcm
        self.assertEqual(len(pcm), 4*len(dry))
        for i, row in enumerate(dry):
            for ch, expected in enumerate(row):
                self.assertAlmostEqual(pcm[4*i+ch], expected, delta=2e-8)

    def test_earcon_diagnostics_and_reset(self):
        if library.abi < (1, 113):
            self.skipTest('MHAS earcons require ABI 1.113')
        from mpegh_fd_cli import EARCON_INFO, EARCON_CONFIG, EARCON_LAST, earcon_pcm

        main = CFG + TRIM + packet(2, frame(GAINS[0]))
        head = EARCON_INFO + EARCON_CONFIG
        pcm = earcon_pcm(4)
        # A side-stream packet contributes bytes but no AU or samples.
        # EOF must still detect either an open earcon or a pending main trim.
        cases = ((head, packet(17, b'\x80\x01', 2049), 'corrupt', 'base'),
                 (head + EARCON_LAST, pcm[:-1], 'truncated', 'framing'),
                 (head + pcm, b'', 'truncated', 'base'),
                 (TRIM + head + EARCON_LAST + pcm, b'', 'truncated', 'base'),
                 (head, packet(17, b'\x80\x00', 2050), 'unsupported', 'base'))
        with library.mpegh_reader(epoch=71) as reader:
            for prior, bad, status, stage in cases:
                with self.subTest(status=status, stage=stage, offset=len(prior)):
                    output = reader.decode([main + prior + bad])
                    self.assertEqual(next(output).frames, N-96)
                    with self.assertRaises(ooa.Error) as error:
                        next(output)
                    d = error.exception.diagnostic
                    self.assertEqual((error.exception.status_name, d['stage']), (status, stage))
                    self.assertEqual((d['byte'], d['access_unit'], d['sample']), (len(main+prior), 1, N-96))
                reader.reset()
            block, = reader.decode([CFG + head + EARCON_LAST + pcm + packet(2, frame(GAINS[0]))])
            self.assertEqual((block.epoch, block.access_unit, block.start_sample), (71+len(cases), 0, 0))
            self.check_pcm(block, GAINS[0])

    def test_fixed_object_refresh(self):
        self.require_objects()
        # Both objects start at the same fixed position. An absolute
        # update carries only object 1's gain, then a two-bit delta
        # changes the gains by +1 and -1 after absent and empty payloads.
        w = oam.word
        position = ('1' '1' + w(14, 8) + '1' + w(-4, 6) + '1' + w(6, 4)
                    + '00' + w(32, 7) + w(20, 7) + '1' + w(0, 7))
        absolute = '01' '0' '1' + w(24, 7)
        delta = '00' '1' '000' '1' '01' '1' '000' '1' '11'
        before = ((14, -4, 6, 32), (14, -4, 6, 20))
        after = (before[0], (0, 0, 0, 24))
        changed = ((14, -4, 6, 33), (0, 0, 0, 23))

        # New intra data fixes gain instead. Refreshing only object 0
        # gives it gain code zero (-16 dB), followed by a turn on object 1.
        gain = ('1' '00' + w(20, 8) + w(-20, 8) + '01' + w(0, 6)
                + '01' + w(3, 4) + '1' + w(24, 7) + '1' + w(0, 7))
        left = '01' '1' + w(12, 8) + w(4, 6) + w(5, 4) + '0'
        turn = '00' '0' '1' '000' '1' '01' '00'
        pair = ((20, 0, 3, 24), (-20, 0, 3, 24))
        moved = ((12, 4, 5, 0), pair[1])
        end = (moved[0], (-19, 0, 3, 24))
        targets = (before, after, after, after, changed, pair, moved, end)
        payloads = (align(position), align(absolute), None, b'', align(delta), align(gain), align(left), align(turn))
        # Keep both spectral histories on the first refresh. HISTORY[9]
        # repeats the same spectrum with both arithmetic contexts reset.
        spectra = (0, 1) + (9,) * (len(payloads) - 2)
        raw = [history_with_extension(i, oam.extension(md)) for i, md in zip(spectra, payloads)]
        cfg = oam.config(sequence='P', step=N)
        with library.mpegh_reader(objects=True, input_mode='access_unit', raw_config=cfg) as reader:
            if library.abi < (1, 112):
                with self.assertRaises(ooa.Error) as failed:
                    list(reader.decode(raw[:2]))
                self.assertEqual(failed.exception.status_name, 'unsupported')
                return
            blocks = list(reader.decode(raw))
        self.assertEqual(len(blocks), len(targets))
        dry = reference([HISTORY[i][1] for i in spectra])
        for i, block in enumerate(blocks):
            self.check_reference(block, dry[i*N:(i+1)*N], (), objects=2)
            self.check_object_updates(block, 0, (targets[max(i-1, 0)], targets[i]), (N,))

    def test_object_repeated_timeline(self):
        self.require_objects()
        if not oam.can_reuse_oam(library):
            self.skipTest('requires dependent OAM reuse')
        # Each AU carries a different CPE spectrum. Omitted OAM repeats
        # the decoded targets and relative times, never the coded deltas.
        dry = reference([pair for _, pair in HISTORY[:6]])
        move, end = oam.MOVED, oam.END
        for step, change, ends, targets in (
                (1024, oam.metadata(1024)[1], (N,), (move,)),
                (512, oam.metadata(512)[1], (512, N), (move, end)),
                (256, align('1' + oam.DELTA + '01' + oam.ABSOLUTE + '0'), (256, 768, N), (move, end, end)),
                (256, align('01' + oam.DELTA + '01' + oam.ABSOLUTE), (512, N), (move, end))):
            first = oam.metadata(step)[0]
            # A new delta in the last slot updates the already moved
            # first object. Object 2 keeps its previous absolute value.
            delta = align(oam.DELTA if step == N else '0' * (N//step - 1) + '1' + oam.DELTA)
            last = targets[-1]
            after = ((0, 6, 3, 12), last[1])
            for fragmented in (False, True):
                cfg = oam.config(sequence='P', step=step, fragmented=fragmented)
                for missing in (None, b''):
                    with self.subTest(ends=ends, fragmented=fragmented, missing=missing):
                        payloads = (first, change, missing, missing, delta, missing)
                        fields = [oam.extension(data, segment='11' if fragmented and data else '')
                                  for data in payloads]
                        raw = [history_with_extension(i, field) for i, field in enumerate(fields)]
                        with library.mpegh_reader(objects=True, input_mode='access_unit', raw_config=cfg) as reader:
                            blocks = list(reader.decode(raw))
                        self.assertEqual(len(blocks), len(raw))
                        for i, block in enumerate(blocks):
                            self.assertEqual((block.independent, block.access_unit, block.start_sample),
                                             (i == 0, i, i*N))
                            self.check_reference(block, dry[i*N:(i+1)*N], (), objects=2)
                        self.check_object_updates(blocks[1], 0, (oam.MIDDLE, *targets), ends)
                        for block in blocks[2:4]:
                            self.check_object_updates(block, 0, (last, *targets), ends)
                        self.check_object_updates(blocks[4], 0, (last, after), (N,))
                        self.check_object_updates(blocks[5], 0, (after, after), (N,))

    def test_fragmented_object_clock(self):
        if library.abi < (1, 123) or not hasattr(ooa, 'MPEGH_FD_METADATA_AT_END'):
            self.skipTest('completion-AU timing requires ABI 1.123')
        from fixtures.mpegh_segments import objects
        config, split, plain = objects(preroll=True)
        options = dict(input_mode='access_unit', raw_config=config, objects=True)
        with library.mpegh_reader(**options) as reader:
            explicit = list(reader.decode(plain))
        with library.mpegh_reader(**options, metadata_at_end=True) as reader:
            full = list(reader.decode(split))
        self.assertEqual(len(full), 5)
        dry = reference([HISTORY[0][1], *(pair for _, pair in HISTORY[:5])])[N:]
        for i, block in enumerate(full):
            self.assertEqual(block.pcm, explicit[i].pcm)
            self.assertEqual(block.object_updates, explicit[i].object_updates)
            self.check_reference(block, dry[i*N:(i+1)*N], (), objects=2)
            if i < 3:
                self.check_object_updates(block, 0, (oam.MIDDLE, oam.START, oam.MIDDLE))
            else:
                self.check_object_updates(block, 0, (oam.MIDDLE if i == 3 else oam.END, oam.MOVED, oam.END))

        # Drop the whole stop AU. The next AU must still replay its new
        # targets. The clock and byte offsets belong to the individual packets.
        cuts = ((0, 0), (318, 0), (0, 19), (N, 0), (0, 0))
        stream, ranges = trimmed_mhas(config, split, cuts)
        with library.mpegh_reader(objects=True, metadata_at_end=True) as reader:
            blocks = list(reader.decode(stream[i:i+1] for i in range(len(stream))))
        self.assertEqual(len(blocks), 5)
        clock = 0
        for i, (block, (head, tail)) in enumerate(zip(blocks, cuts)):
            self.assertEqual((block.source_byte_offset, block.source_bytes), ranges[i])
            self.assertEqual((block.access_unit, block.start_sample), (i, clock))
            self.assertEqual(block.pcm, full[i].pcm[2*head:2*(N-tail)])
            self.assertEqual(block.object_updates, full[i].object_updates)
            clock += N - head - tail

    def test_fragment_interruptions(self):
        if library.abi < (1, 123) or not hasattr(ooa, 'MPEGH_FD_METADATA_AT_END'):
            self.skipTest('completion-AU timing requires ABI 1.123')
        from fixtures.mpegh_segments import objects, unit
        config, split, _ = objects()
        first, change = oam.metadata()
        with library.mpegh_reader(objects=True, metadata_at_end=True, input_mode='access_unit',
                                  raw_config=config) as reader:
            for prefix, bad, status in (
                    (0, unit(0, first[:2], '10'), 'unsupported'),
                    (1, unit(1, change, '01'), 'corrupt'),
                    (1, unit(1, change, '00'), 'corrupt'),
                    (2, unit(2, None, ''), 'corrupt'),
                    (2, unit(2, b'', ''), 'corrupt'),
                    (2, unit(2, change, '11'), 'corrupt'),
                    (2, unit(2, change, '10'), 'corrupt'),
                    (2, unit(0, first, '11'), 'corrupt'),
                    (2, unit(2, change[1:-1], '01'), 'corrupt')):
                with self.subTest(prefix=prefix, bad=bad.hex()):
                    reader.reset()
                    with self.assertRaises(ooa.Error) as error:
                        list(reader.decode([*split[:prefix], bad]))
                    self.assertEqual(error.exception.status_name, status)
                    self.assertEqual(error.exception.diagnostic['access_unit'], prefix)

    def test_maximum_fragmented_trajectory(self):
        if library.abi < (1, 123) or not hasattr(ooa, 'MPEGH_FD_METADATA_AT_END'):
            self.skipTest('completion-AU timing requires ABI 1.123')
        from fixtures.mpegh_segments import unit
        # LC Level 4, 28 signals. Shared, variable initial fields include
        # three-axis spread and priority. Use every delta in all four slots.
        config = oam.config(sequence='P' * 14, fragmented=True, oam=align('10' '000011' '010'))
        fields = ('00000000', '000000', '0011', '0100000', '0' * 16, '101')
        first = align('11' + ''.join('01' + f for f in fields) + '000')
        tail = ''.join('1' + '0' * n for n in (7, 5, 8, 8, 6, 5, 4))
        unchanged = '11111' + oam.word(0, 9) + tail
        moved = '11111' + oam.word(1, 9) + tail
        change = align(('100' + unchanged * 28) * 3 + '100' + unchanged * 27 + moved)
        parts = [unit(0, first, '11', pairs=14)]
        for i, flags in enumerate(('10', '00', '00', '01')):
            parts.append(unit(i+1, change[225*i:225*(i+1)], flags, pairs=14))
        with library.mpegh_reader(objects=True, spread=True, metadata_at_end=True, input_mode='access_unit',
                                  raw_config=config) as reader:
            *_, stop = reader.decode(parts)
            self.assertEqual((stop.channels, len(stop.object_updates)), (28, 112))
            self.assertEqual([u.last.azimuth for u in stop.object_updates], [0.] * 111 + [1.5])
            reader.reset()
            parts[-1] = unit(4, change[675:] + b'\0', '01', pairs=14)
            with self.assertRaises(ooa.Error) as error:
                list(reader.decode(parts))
            self.assertEqual((error.exception.status_name, error.exception.diagnostic['access_unit']),
                             ('unsupported', 4))

    def require_priority(self):
        self.require_objects()
        if library.abi < (1, 115):
            self.skipTest('dynamic object priority requires ABI 1.115')

    def test_priority_motion_and_reuse(self):
        self.require_priority()
        from mpegh_oam import LEFT, RIGHT, TRIMS, priority_program, priority_reference
        cfg, raw = priority_program(True)
        _, units = priority_program(False)
        with library.mpegh_reader(objects=True, input_mode='access_unit', raw_config=cfg) as reader:
            full = list(reader.decode(raw))
        with library.mpegh_reader(objects=True) as reader:
            stream = b''.join(units)
            blocks = list(reader.decode(stream[i:i+1] for i in range(len(stream))))
            reader.reset(epoch=0)
            self.assertEqual(list(reader.decode(units, preroll=2)), blocks[2:])
        # AU 1 is completely trimmed but its two new targets return
        # on the subsequent missing and zero-length OAM elements.
        half = ((RIGHT, LEFT, RIGHT), (512, N))
        moves = (((RIGHT, LEFT, RIGHT, RIGHT), (256, 768, N)), half, half, half,
                 ((RIGHT, LEFT, LEFT, LEFT), (256, 768, N)),
                 ((LEFT, RIGHT), (N,)), ((RIGHT, LEFT), (N,)))
        dry, clock = priority_reference(), 0
        self.assertEqual((len(full), len(blocks)), (len(moves), len(moves)))
        for i, ((states, ends), trim, whole, block) in enumerate(zip(moves, TRIMS, full, blocks)):
            self.check_reference(whole, dry[i*N:(i+1)*N], (), objects=2)
            self.check_object_updates(whole, 0, states, ends)
            self.assertEqual(block.object_updates, whole.object_updates)
            head, tail = max(trim, 0), max(-trim, 0)
            self.assertEqual((block.access_unit, block.start_sample, block.trim_start, block.trim_end,
                              block.frames), (i, clock, head, tail, N-head-tail))
            self.assertEqual(block.pcm, whole.pcm[2*head:2*(N-tail)])
            clock += block.frames

    def test_priority_spread_and_truncation(self):
        self.require_priority()
        from fixtures import mpegh_spread as spread
        cfg = oam.config(sequence='S', oam=align('11010'))
        seed = oam.au(0, align('1' + spread.POSITION + spread.MAX + '010'), sequence='S')
        # The two-bit priority change follows three independently coded
        # spread differences.
        move = oam.au(1, align('00' '1' '000' '0000' '111' '111' '111' '101'), sequence='S')
        with library.mpegh_reader(objects=True, spread=True, input_mode='access_unit', raw_config=cfg) as reader:
            first, second = (reader.push(au)[1] for au in (seed, move))
            self.assertEqual(first.object_updates[0].last.spread, (180, 90, 15.5))
            self.assertEqual(second.object_updates[0].first, first.object_updates[0].last)
            w, h, d = second.object_updates[0].last.spread
            self.assertEqual((w, h), (178.5, 87))
            self.assertAlmostEqual(d, (2**(14/3)-1)/2)
            if library.abi >= (1, 121):
                absolute = oam.au(1, align('01' '1' + spread.POSITION + spread.ZERO + '011'), sequence='S')
                _, updated = reader.push(absolute)
                target, = updated.object_updates
                self.assertEqual(target.first, second.object_updates[0].last)
                self.assertEqual(target.last.spread, (0, 0, 0))
        cfg = oam.config(step=N, oam=align('11011'))
        payload = align(oam.intra(oam.START) + '00000111')
        with library.mpegh_reader(objects=True, input_mode='access_unit', raw_config=cfg) as reader:
            with self.assertRaises(ooa.Error) as failed:
                reader.push(oam.au(0, payload[:-1]))
            self.assertEqual(failed.exception.status_name, 'corrupt')

    def test_render_repeated_object_ramps(self):
        self.require_objects()
        if not oam.can_reuse_oam(library) or not library.capabilities()['scene_render']:
            self.skipTest('requires dependent OAM reuse and scene rendering')
        # The first AU ends with X on R at -12 dB. Each following AU
        # moves X to L at unity by sample 511, then back to R by 1023.
        left = ((20, 0, 3, 32), (-20, 0, 3, 20))
        right = ((-20, 0, 3, 8), (20, 0, 3, 32))
        payload = align('1' + oam.intra(left) + '1' + oam.intra(right))
        raw = [history_with_extension(i, oam.extension(data)) for i, data in enumerate((payload, None, b''))]
        stream = packet(1, oam.config(sequence='P')) + b''.join(packet(2, au) for au in raw)
        dry = reference([pair for _, pair in HISTORY[:3]])
        with library.mpegh_reader(objects=True) as reader, library.renderer('2.0', sample_rate=RATE) as renderer:
            first, absent, empty = reader.decode(stream[i:i+1] for i in range(len(stream)))
            renderer.process(first.scene())
            for i, block in enumerate((absent, empty), 1):
                out = renderer.process(block.scene())
                self.assertEqual((out.start_sample, out.sample_count), (i*N, N))
                self.check_object_mix(out, dry, i, bed=False, head=0, tail=0, pair=0)

    def test_object_metadata_errors_and_reset(self):
        self.require_objects()
        first, second = oam.frames()
        bad_units = [(oam.au(0, None), 'unsupported'), (oam.au(0, b''), 'corrupt'),
                     (oam.au(1, b'\0'), 'corrupt')]
        if not oam.can_reuse_oam(library):
            bad_units.append((oam.au(1, None), 'unsupported'))
        with library.mpegh_reader(objects=True, input_mode='access_unit', raw_config=oam.config()) as reader:
            for bad, status in bad_units:
                reader.push(first)
                with self.assertRaises(ooa.Error) as failed:
                    reader.push(bad)
                self.assertEqual(failed.exception.status_name, status)
                d = failed.exception.diagnostic
                self.assertEqual((d['access_unit'], d['byte'], d['sample']), (1, len(first), N))
                reader.reset()
            cold_entries = (second, oam.au(1, None), oam.au(1, b''))
            for dependent in cold_entries:
                with self.assertRaises(ooa.Error) as cold:
                    reader.push(dependent)
                self.assertEqual(cold.exception.status_name, 'unsupported')
                reader.reset()
            recovered, = reader.decode([first])
            self.assertEqual((recovered.start_sample, recovered.epoch, recovered.object_count),
                             (0, len(bad_units) + len(cold_entries), 2))

    def test_partial_packets_and_pending_input(self):
        first, second, third = (packet(2, frame(g)) for g in GAINS[:3])
        with library.mpegh_reader() as reader:
            self.assertEqual(reader.push(CFG + first), (len(CFG), None))
            self.assertEqual(reader.push(first[:-1]), (len(first)-1, None))
            used, block = reader.push(first[-1:] + second)
            self.assertEqual((used, block.access_unit), (1, 0))
            reader.reset()
            source = bytearray(CFG + first + second)
            pending = reader.decode([source])
            self.assertEqual(next(pending).pcm, block.pcm)
            source[:] = bytes(len(source))
            pending.close()
            used, block = reader.push(third)
            self.assertEqual((used, block.access_unit), (0, 1))
            self.check_pcm(block, GAINS[1], GAINS[0])
            used, block = reader.push(third)
            self.assertEqual((used, block.access_unit), (len(third), 2))
            self.assertIs(reader.finish(), ooa.END)
            self.assertIs(reader.finish(), ooa.END)
            reader.reset()
            pending = reader.decode([CFG + first + second])
            next(pending)
            reader.reset()
            self.assertEqual(list(pending), [])
            cold, = reader.decode([CFG + third])
            self.check_pcm(cold, GAINS[2])

    def test_diagnostics_and_recovery(self):
        first = CFG + TRIM + packet(2, frame(GAINS[0]))
        good = frame(GAINS[1])
        excess_padding = good + b'\x00'
        with library.mpegh_reader(epoch=18) as reader:
            for suffix, status, stage in ((packet(2, good)[:-1], 'truncated', 'framing'),
                                           (packet(2, excess_padding), 'corrupt', 'base')):
                with self.assertRaises(ooa.Error) as failed:
                    list(reader.decode([first + suffix]))
                self.assertEqual(failed.exception.status_name, status)
                d = failed.exception.diagnostic
                self.assertEqual(d, reader.diagnostic())
                self.assertEqual((d['byte'], d['access_unit'], d['sample']), (len(first), 1, N-96))
                self.assertEqual((d['stage'], d['epoch']), (stage, reader.epoch))
                with self.assertRaises(ooa.Error) as retry:
                    reader.push(first)
                self.assertEqual(retry.exception.diagnostic, d)
                reader.reset()
            recovered, = reader.decode([first])
            self.assertEqual((recovered.epoch, recovered.access_unit, recovered.start_sample), (20, 0, 0))
            self.check_pcm(recovered, GAINS[0])

    def test_input_contract(self):
        for options in (dict(input_mode='access_unit'), dict(raw_config=STEREO)):
            with self.assertRaises(ooa.Error) as invalid:
                library.mpegh_reader(**options)
            self.assertEqual(invalid.exception.status_name, 'invalid_argument')
        with library.mpegh_reader(input_mode='access_unit', raw_config=STEREO) as reader:
            with self.assertRaises(ooa.Error) as empty:
                reader.push(b'')
            self.assertEqual(empty.exception.status_name, 'invalid_argument')
            raw = frame(GAINS[0])
            used, block = reader.push(raw)
            self.assertEqual((used, block.frames), (len(raw), N))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('library')
    parser.add_argument('python_dir')
    parser.add_argument('--disabled', action='store_true')
    args = parser.parse_args()
    from python_wrapper_tests import preload_sanitizer
    preload_sanitizer(args.library)
    sys.path.insert(0, args.python_dir)
    import ooa
    library = ooa.Library(args.library)
    unittest.main(argv=sys.argv[:1], defaultTest='Availability' if args.disabled else None)
