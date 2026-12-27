# SPDX-License-Identifier: Apache-2.0
"""Elementary file boundaries, carrier recovery and output ownership."""
import json
import math
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

from truehd_render_clock import stream
from dts_cli import static_metadata
from dts_express import wrap, content, embedded_unit, subwoofer, tonal
from dts_express_presentations import multiplex
from dts_exss_chain import substream
from dts_exss_mix import lbr
from dts_hd_mp4_cli import hd as core_track
from fixtures.dts_embedded import embedded, packet, split, split_core
from fixtures.dts_lbr_residual import chunk

HERE = Path(__file__).parent


def swap(data):
    out = bytearray(len(data))
    out[::2], out[1::2] = data[1::2], data[::2]
    return bytes(out)


def xll_ramps(order, count, frames, muted, faded):
    """Independent Q23 ramps in playback order, indexed by the AU when due."""
    sample = struct.Struct('<f')
    row = struct.Struct(f'<{len(order)}f')
    pcm = bytearray()
    for au in range(count):
        if au in muted:
            pcm += bytes(frames * row.size)
            continue
        for i in range(frames):
            gain = sample.unpack(sample.pack(i / (frames - 1)))[0] if au in faded else 1
            scale = (-gain if i % 2 else gain) / 2**23
            pcm += row.pack(*((1301 * (ch + 1) + 10000 * au + i) * scale for ch in order))
    return pcm


class DtsFiles(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.work = Path(directory.name)
        subprocess.run([GENERATOR, self.work], check=True)
        self.src = self.work / 'in.dts'
        self.dst = self.work / 'out.f32le'

    def decode(self, *args, codec='dts', code=0):
        result = subprocess.run([TOOL, 'decode', codec, self.src, self.dst, *args],
                                capture_output=True, timeout=15)
        self.assertEqual(result.returncode, code, result.stderr)
        if code:
            self.assertFalse(result.stdout)
            self.assertFalse(self.dst.exists())
            return
        pcm = self.dst.read_bytes()
        self.dst.unlink()
        return json.loads(result.stdout), pcm


class NativeCore(DtsFiles):
    def test_in_asset_core(self):
        for name, kind, channels, output in [('ma-stereo', 19, 2, 'dts-core'),
                                              ('ma-stereo', 21, 2, 'dts-xll-core'),
                                              ('fixed', 21, 8, 'dts-fixed-heights')]:
            units = core_track(self.work / f'{name}.dts').samples
            self.src.write_bytes(b''.join(units))
            expected, reference = self.decode(codec=output)
            if name == 'fixed':
                # The 7.1 compatibility bed is coded independently of Core.
                bed = self.decode(codec='dts-xll')
            self.src.write_bytes(b''.join(embedded(units, kind, channels)))
            info, actual = self.decode(codec=output)
            self.assertEqual(info, expected)
            self.assertTrue(any(reference) and actual == reference)
            self.assertEqual(self.decode('--preroll', '1', codec=output)[1],
                             reference[512 * info['channels'] * 4:])
            if name == 'fixed':
                self.assertEqual(self.decode(codec='dts-xll'), bed)
            else:
                self.decode(codec='dts-xll', code=1)

        base = split(units[0])[0]
        prefix = packet([base], channels=6)
        for wrong in (packet([base], channels=2), packet([base], channels=6, sync=False),
                      packet([base], channels=6, rate=44100), packet([base], channels=6, declared=191)):
            self.src.write_bytes(prefix + wrong)
            self.decode(codec='dts-core', code=1)

    def test_raw_sum_flags(self):
        # AMODE 3 requests the matrix while both raw flags stay clear.
        data = bytearray(core_track(self.work / 'core.dts').samples[0])
        data[8] |= 0x40
        self.src.write_bytes(data)
        frame = json.loads(subprocess.check_output([TOOL, 'inspect', 'dts', self.src]))
        self.assertEqual((frame['audio_mode'], frame['sumf'], frame['sums']), (3, False, False))

        surround = bytearray(core_track(self.work / 'xxch-5.dts').samples[0])
        for mask in (0x10, 0x20, 0x30):
            surround[12] = (surround[12] & ~0x30) | mask
            self.src.write_bytes(surround)
            frame = json.loads(subprocess.check_output([TOOL, 'inspect', 'dts', self.src]))
            self.assertEqual((frame['sumf'], frame['sums']), (bool(mask & 32), bool(mask & 16)))
            self.assertEqual(frame['assets'][0]['component_mask'], 0x41)

    def test_dual_mono_timing(self):
        self.src.write_bytes((self.work / 'core-varying.dts').read_bytes())
        _, stereo = self.decode(codec='dts-core')
        self.decode(codec='dts-mono-a', code=1)
        self.src.write_bytes((self.work / 'core-dual.dts').read_bytes())
        self.decode(codec='dts-core', code=1)
        lines = subprocess.check_output([TOOL, 'inspect', 'dts', self.src]).splitlines()
        frames = [json.loads(line) for line in lines]
        self.assertEqual([(f['core_samples'], f['core_padding_samples'], f['core_output_samples'])
                          for f in frames[1:]], [(320, 31, 351), (192, 1, 193)])
        for ch, codec in enumerate(('dts-mono-a', 'dts-mono-b')):
            with self.subTest(codec=codec):
                info, pcm = self.decode(codec=codec)
                self.assertEqual((info['speakers'], info['frames']), (['FC'], 1056))
                plane = b''.join(stereo[i:i + 4] for i in range(4 * ch, 1024 * 8, 8))
                expected = plane[:832 * 4] + bytes(31 * 4) + plane[832 * 4:] + bytes(4)
                self.assertEqual(pcm, expected)
                self.assertEqual(self.decode('--preroll', '2', codec=codec)[1], expected[-193 * 4:])

    def test_history_and_backend_selection(self):
        for codec, name, profile, channels in (('dts-core', 'core-varying', 'native_core', 2),
                                               ('dts-xll-core', 'residual', 'native_xll_core', 8),
                                               ('dts-fixed-heights', 'fixed', 'native_fixed_heights', 12)):
            with self.subTest(codec=codec):
                data = (self.work / f'{name}.dts').read_bytes()
                self.src.write_bytes(data * 3 if name == 'residual' else data)
                report, pcm = self.decode(codec=codec)
                self.assertEqual((report['backend_profile'], report['channels'], report['fallback_units']),
                                 (profile, channels, 0))
                self.assertEqual(len(pcm), 3 * 512 * channels * 4)
                self.assertEqual(report['height_units'], 3 if channels == 12 else 0)
                info, suffix = self.decode('--preroll', '1', codec=codec)
                self.assertEqual((info['preroll_units'], info['frames']), (1, 1024))
                self.assertEqual(suffix, pcm[512 * channels * 4:])
                self.decode('--preroll', '3', codec=codec, code=1)
                self.src.write_bytes(self.src.read_bytes()[:-1])
                self.decode(codec=codec, code=1)
        self.src.write_bytes((self.work / 'core.dts').read_bytes())
        self.decode(codec='dts-xll-core', code=1)
        self.src.write_bytes((self.work / 'bed-only.dts').read_bytes())
        self.assertEqual(self.decode(codec='dts-xll-core')[0]['channels'], 8)
        self.decode(codec='dts-fixed-heights', code=1)


class RearJoint(DtsFiles):
    def test_in_asset_xxch(self):
        for rate, name in [(48000, 'xxch-5'), (44100, '44100-xxch-5')]:
            units = core_track(self.work / f'{name}.dts').samples
            self.src.write_bytes(b''.join(units))
            expected, reference = self.decode(codec='dts-hra')
            self.src.write_bytes(b''.join(embedded(units, 20, 8, rate)))
            info, actual = self.decode(codec='dts-hra')
            self.assertEqual(info, expected)
            self.assertTrue(actual == reference)
            self.assertEqual(self.decode(codec='dts-core')[0]['channels'], 6)

    def test_split_primary_numbering(self):
        from dts_xxch_reference_extensions import Join96, unit

        # With a 1+4 split, the fifth channel can pick a different active
        # source under either numbering for all three interior indices.
        for code in range(1, 5):
            self.src.write_bytes(unit(0, 5, 'x96', 48000, external=True, es=False,
                                      high_sets=((0,), (1, 2, 3, Join96(code)))))
            dca = self.decode('--joint-coding', 'dca', codec='dts-hra')[1]
            if code < 4:
                local = self.decode('--joint-coding', 'local', codec='dts-hra')[1]
                self.assertNotEqual(local, dca)
                for mode in ('dts-native-auto', 'dts-hra', 'dts-96-24'):
                    self.decode(codec=mode, code=1)
            else:
                # Index 4 would copy the target itself in local numbering.
                self.decode('--joint-coding', 'local', codec='dts-hra', code=1)
                self.assertTrue(self.decode(codec='dts-native-auto')[1] == dca)

    def test_reordered_high_joint_history(self):
        from dts_xxch_reference_extensions import Join96, PRIMARY, unit

        # Move the copied high band between Lsr and Rsr on every AU.
        # It becomes the independent predictor input on the next AU.
        direct, joint = [], []
        for i in range(4):
            source = 5 + i % 2
            args = dict(external=False, es=False, prediction=True)
            direct.append(unit(i, 7, 'xbr+x96', 48000, high_sets=(PRIMARY, (source, source)), **args))
            sets = (PRIMARY[:3], PRIMARY[3:], (source,), (Join96(1),))
            joint.append(unit(i, 7, 'xbr+x96', 48000, high_sets=sets, split=True, **args))
        self.src.write_bytes(b''.join(direct))
        reference = self.decode(codec='dts-hra')[1]
        self.src.write_bytes(b''.join(joint))
        self.decode(codec='dts-native-auto', code=1)
        for skip in (0, 1, 2, 3):
            _, pcm = self.decode('--joint-coding', 'dca', '--preroll', str(skip), codec='dts-hra')
            self.assertTrue(pcm == reference[skip * 1024 * 8 * 4:])

    def test_numbering_controls(self):
        from dts_xxch_reference import compare, WaveError

        def render(case, *args, code=0):
            self.src = self.work / f'xxch-{case}.dts'
            return self.decode(*args, codec='dts-hra', code=code)

        def export(case, pcm):
            # Write in WAVE mask order (rears before sides).
            samples = b''.join(struct.pack('<8f', *v[:4], *v[6:], *v[4:6])
                               for v in struct.iter_unpack('<8f', pcm))
            fmt = struct.pack('<HHIIHHHHI', 0xfffe, 8, 96000, 96000 * 32, 32, 32, 22, 32, 0x63f)
            fmt += bytes.fromhex('0300000000001000800000aa00389b71')
            path = self.work / f'xxch-{case}.wav'
            path.write_bytes(b'RIFF' + struct.pack('<I', 60 + len(samples)) + b'WAVEfmt ' +
                             struct.pack('<I', 40) + fmt + b'data' + struct.pack('<I', len(samples)) + samples)

        render('join', code=1)
        render('join', '--joint-coding', 'invalid', code=2)
        render('join', '--joint-coding', 'local', '--joint-coding', 'dca', code=2)
        self.decode('--joint-coding', 'dca', codec='dts-core', code=2)
        controls = {case: render(case)[1] for case in ('lsr', 'rss')}
        for case, pcm in controls.items():
            export(case, pcm)
        for coding, role in [('local', 'lsr'), ('dca', 'rss')]:
            report, pcm = render('join', '--joint-coding', coding)
            self.assertEqual(report['joint_coding'], coding)
            self.assertEqual(pcm, controls[role])
            export('join', pcm)
            self.assertEqual(compare(self.work)['joinx96_1_matches'], role)
        export('join', bytes(len(pcm)))
        self.assertIsNone(compare(self.work)['joinx96_1_matches'])
        export('rss', controls['lsr'])
        with self.assertRaises(WaveError):
            compare(self.work)


class DtsPreroll(DtsFiles):
    def test_core_history_and_output_range(self):
        self.src.write_bytes((self.work / 'core-varying.dts').read_bytes())
        report, pcm = self.decode()
        self.assertNotIn('preroll_units', report)
        self.assertEqual(len(pcm), 3 * 512 * 2 * 4)
        for n in (0, 1, 2):
            info, suffix = self.decode('--preroll', str(n))
            self.assertEqual(suffix, pcm[n * 512 * 2 * 4:])
            self.assertEqual(info, dict(report, preroll_units=n, access_units=3 - n, frames=(3 - n) * 512))
        for n in (3, 4):
            self.decode('--preroll', str(n), code=1)

    def test_residual_recovery(self):
        residual = (self.work / 'residual.dts').read_bytes()
        fixed = (self.work / 'fixed.dts').read_bytes()
        # The first fixed-height AU has identical Core history and an independent bed.
        self.src.write_bytes(fixed[:len(fixed) // 3] + residual * 2)
        _, reference = self.decode()
        self.src.write_bytes(residual * 3)
        # Only C uses a Core residual. Build the other seven bed planes
        # and all four height channels from the authored Q23 ramps.
        _, core = self.decode(codec='dts-core')
        centre = [round(frame[2] * 2**23) for frame in struct.iter_unpack('<6f', core)]
        bed, expanded = bytearray(), bytearray()
        for index, value in enumerate(centre):
            i = index % 512
            row = [(-1 if i % 2 else 1) * (1301 * (c + 1) + i)
                   for c in (1, 2, 0, 3, 4, 5, 6, 7, 8, 9, 10, 11)]
            row[2] += value
            bed += struct.pack('<8f', *(v / 2**23 for v in row[:8]))
            for height, dest in enumerate((0, 1, 6, 7), 8):
                row[dest] -= (row[height] * 23170 + 16384) >> 15
            expanded += struct.pack('<12f', *(v / 2**23 for v in row))
        self.assertEqual(expanded[512 * 12 * 4:], reference[512 * 12 * 4:])
        for mode, expected, channels in (('dts', expanded, 12), ('dts-bed', bed, 8)):
            with self.subTest(mode=mode):
                full, pcm = self.decode(codec=mode)
                self.assertEqual((full['backend_profile'], full['access_units'], full['frames'],
                                  full['channels'], full['height_units'], full['fallback_units']),
                                 ('hd_ma_x', 3, 1536, channels, 3 if channels == 12 else 0, 0))
                self.assertEqual(pcm, expected)
                for skip in (0, 1):
                    info, suffix = self.decode('--preroll', str(skip), codec=mode)
                    self.assertEqual(info, dict(full, preroll_units=skip, access_units=3 - skip,
                                               frames=(3 - skip) * 512, height_units=3 - skip if channels == 12 else 0))
                    self.assertEqual(suffix, expected[skip * 512 * channels * 4:])

    def test_xxch_profile_and_joint_numbering(self):
        # Construction 3 carries XXCH inside the Core. Construction 5
        # carries the same signals in ExSS. The legacy labels distinguish
        # their carriers, while the HRA reader decodes both extensions.
        for prefix, rate in (('', 48000), ('44100-', 44100)):
            for construction, profile in ((3, 'es'), (5, 'hd_hra')):
                self.src = self.work / f'{prefix}xxch-{construction}.dts'
                _, reference = self.decode(codec='dts-hra')
                for mode in ('dts', 'dts-bed'):
                    with self.subTest(mode=mode, src=self.src.name):
                        report, pcm = self.decode(codec=mode)
                        self.assertEqual((report['backend_profile'], report['sample_rate'], report['channels']),
                                         (profile, rate, 8))
                        self.assertEqual(pcm, reference)

        # For JOINX96=1 the two interpretations address different high
        # bands. Only compatibility selectors imply the DCA convention.
        self.src = self.work / 'xxch-join.dts'
        self.decode(codec='dts-native-auto', code=1)
        _, reference = self.decode('--joint-coding', 'dca', codec='dts-hra')
        for mode in ('dts', 'dts-bed'):
            report, pcm = self.decode(codec=mode)
            self.assertEqual(report['backend_profile'], 'hd_hra')
            self.assertEqual(pcm, reference)

    def test_programme_selection_and_grouped_core(self):
        source = self.work / 'core-span-1024.dts'
        self.src.write_bytes(source.read_bytes())
        _, reference = self.decode(codec='dts-core')
        parts = [part for unit in core_track(source).samples
                 for part in split_core(unit, 2, cuts=(4,), inherit=True)]
        for mode in ('dts', 'dts-bed'):
            with self.subTest(mode=mode):
                self.src.write_bytes(b''.join(parts))
                args = ('--presentation', '0')
                info, pcm = self.decode(*args, '--preroll', '2', codec=mode)
                self.assertEqual((info['backend_profile'], info['presentation'], info['asset_index'],
                                  info['access_units'], info['core_frames'], info['exss_core_max_aus']),
                                 ('core', 0, 0, 4, 2, 2))
                self.assertEqual(pcm, reference[1024 * 2 * 4:])
                self.decode(*args, '--preroll', '1', codec=mode, code=1)
                self.decode('--presentation', '1', codec=mode, code=1)
                self.src.write_bytes(b''.join(parts[:-1]))
                self.decode(*args, codec=mode, code=1)

    def test_invalid_options_and_rollback(self):
        data = (self.work / 'core.dts').read_bytes()
        self.src.write_bytes(data)
        for args in [(), ('-1',), ('1x',), ('18446744073709551616',), ('0', '--preroll', '1'),
                     ('1', '--coded-stream', '0', '--coded-stream', '1')]:
            self.decode('--preroll', *args, code=2)
        self.decode('--preroll', '1', codec='dts-uhd', code=2)
        for action in [('inspect', 'dts', self.src), ('pack', 'dts', self.src, self.dst)]:
            result = subprocess.run([TOOL, *action, '--preroll', '1'], capture_output=True, timeout=15)
            self.assertEqual(result.returncode, 2)
            self.assertFalse(result.stdout)
            self.assertFalse(self.dst.exists())
        # A missing output path must never create a file named after the option.
        result = subprocess.run([Path(TOOL).resolve(), 'decode', 'dts', self.src, '--preroll'],
                                cwd=self.work, capture_output=True, timeout=15)
        self.assertEqual(result.returncode, 2)
        self.assertFalse((self.work / '--preroll').exists())
        damaged = bytearray(data)
        damaged[47] ^= 1  # A complete Core AU with an invalid subframe sync.
        for invalid in (damaged, data[:-1]):
            self.src.write_bytes(invalid)
            self.decode('--preroll', '1', code=1)


class StreamFiles(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        self.src = Path(work.name) / 'in.bin'
        self.dst = Path(work.name) / 'out.iec'

    def invoke(self, codec, data, *, pack=False, reject=False, options=()):
        self.src.write_bytes(data)
        args = [TOOL, 'pack' if pack else 'inspect', codec, self.src]
        if pack:
            args.append(self.dst)
        args.extend(options)
        result = subprocess.run(args, capture_output=True, timeout=15)
        if reject:
            self.assertGreater(result.returncode, 0, args)
            return result
        self.assertEqual(result.returncode, 0, result.stderr)
        return [json.loads(line) for line in result.stdout.splitlines()]

    def test_probe_boundaries(self):
        ac = bytes.fromhex('ac4000100014f4000020c0400006200000b80100'
                           'ac4100100024f4000020c0400006200000b8010087b4')
        a, b = self.invoke('ac4', ac)
        self.assertEqual((a['sequence'], b['sequence'], b['offset'], b['crc']), (1, 2, 20, True))
        sync = bytes.fromhex('40411bf22a18032060736e') + bytes([0xa5]) * 15
        predicted = bytes.fromhex('71c442e8140b') + bytes([0x5a]) * 11
        a, b = self.invoke('dts-uhd', sync + predicted)
        self.assertEqual((a['bytes'], b['offset'], b['audio_bytes'], b['sync']), (26, 26, 11, False))
        self.invoke('dts-uhd', predicted, reject=True)
        packets = bytes.fromhex('c001a528020b1968018048028000')
        rows = self.invoke('mhas', packets)
        self.assertEqual([(r['offset'], r['type']) for r in rows], [(0, 6), (3, 1), (7, 3), (10, 2)])
        for fmt, data in [('ac4', ac), ('dts-uhd', sync + predicted), ('mhas', packets)]:
            self.invoke(fmt, data[:-1], reject=True)
            self.invoke(fmt, b'', reject=True)

    def test_uhd_explicit_time_codes(self):
        from dts_ace import wrap
        first = wrap(b'audio', b'layout', time_code=0)
        second = wrap(b'predicted')
        third = wrap(b'next', b'layout', time_code=(1 << 36) - 1)
        data = first + second + third
        rows = self.invoke('dts-uhd', data)
        self.assertEqual([r.get('time_code') for r in rows], [0, None, (1 << 36) - 1])
        self.assertNotIn('time_code', rows[1])
        offset = len(first) + len(second)
        damaged = bytes([first[0] ^ 1]) + data[1:]
        point, = self.invoke('dts-uhd-sync', damaged)
        self.assertEqual((point['offset'], point['time_code']), (offset, (1 << 36) - 1))

    def test_uhd_sync_recovery(self):
        from dts_ace import wrap as full_mix
        codec = 'dts-uhd-sync'
        sync = full_mix(b'audio', b'\x01')
        other = full_mix(b'next', b'\x01', rate=44100)
        # A complete, CRC-valid sync AU inside a predictive audio chunk.
        predicted = full_mix(b'prefix' + other + b'suffix')
        bad = bytearray(sync)
        bad[10] ^= 1  # FTOC CRC
        # The last candidate claims more audio than remains at EOF. Search
        # past it to recover the intact sync hidden by its declared length.
        lost = bytes(bad) + full_mix(b'orphan') + full_mix(bytes(511), b'\x01')[:12]
        for prefix in (32768 - 2, 65536 - len(sync) - 8):
            # Split the sync word, then a predictive payload, across reads.
            start = bytes(prefix) + sync + predicted
            data = start + other + lost + sync + other[:3]
            def point(offset, frame, rate, skipped):
                return dict(offset=offset, frame_bytes=len(frame), ftoc_bytes=11, full_channel=True,
                            sample_rate=rate, sample_count=1024, skipped_bytes=skipped)
            self.assertEqual(self.invoke(codec, data), [
                point(prefix, sync, 48000, prefix),
                point(len(start), other, 44100, 0),
                point(len(start) + len(other) + len(lost), sync, 48000, len(lost))])
        for data in (b'', bytes(32768), sync[:-1], bytes(bad)):
            self.assertEqual(self.invoke(codec, data), [])
        self.invoke('dts-uhd', sync + predicted + other, reject=True)
        self.invoke(codec, sync, options=('--coded-stream', '0'), reject=True)

    def test_uhd_sync_straddles_declared_end(self):
        from dts_ace import frame, spectral, wrap
        codec = 'dts-uhd-sync'
        first = frame(spectral(True, False), True, padding=3)
        following = frame(spectral(True, False), True)
        # A missing padding byte puts the next sync word partly inside
        # the preceding AU. The directory alone cannot detect the loss.
        for lost in (1, 2, 3):
            # Either the next probe or the overlap search needs another read.
            for end in (32768, 32764):
                start = end - lost
                raw = bytes(end - len(first)) + first[:-lost] + following
                rows = self.invoke(codec, raw)
                self.assertEqual([(r['offset'], r['frame_bytes'], r['skipped_bytes']) for r in rows],
                                 [(start, len(following), start)])
        # The nested directory is valid but the last byte it claims is
        # also the first byte of the actual next sync word.
        nested = wrap(b'x', b'\x01')
        head = wrap(nested, b'\x01')[:-1]
        rows = self.invoke(codec, head + following)
        self.assertEqual([(r['offset'], r['skipped_bytes']) for r in rows], [(len(head), len(head))])
        # An apparent sync word at the declared boundary may be just
        # padding in the next AU. Require the actual frame, not four bytes.
        padded = frame(spectral(True, False), True, padding=4)
        gap = len(padded) - 4
        head = frame(spectral(True, False), True, padding=gap)[:-gap]
        for marker in (first[:4], wrap(b'x')[:4]):
            rows = self.invoke(codec, head + padded[:-4] + marker)
            self.assertEqual([(r['offset'], r['skipped_bytes']) for r in rows], [(len(head), len(head))])
        # A fully contained sync is opaque even when the next boundary fails.
        predicted = wrap(b'prefix' + following + b'tail')
        stream = first + predicted + b'gap' + following
        rows = self.invoke(codec, stream)
        self.assertEqual([(r['offset'], r['skipped_bytes']) for r in rows],
                         [(0, 0), (len(stream) - len(following), 3)])

    def test_ac4_base_clock_and_splice(self):
        # Table 47 gives five output lengths for each fractional rate.
        for index, lengths in [(3, [1601, 1602, 1601, 1602, 1602]),
                               (8, [800, 801, 801, 801, 801]),
                               (11, [400, 400, 401, 400, 401])]:
            def frame(seq):
                timing = (seq << 12) | (1 << 10) | (index << 6) | 0x34
                return bytes.fromhex('ac400010') + timing.to_bytes(3, 'big') + bytes.fromhex('000020c0400006200000b80100')
            for counters, phases in [([0, 1, 2, 3, 4], [0, 1, 2, 3, 4]),
                                     ([1019, 1020, 1, 0, 0, 1], [4, 0, 1, 2, 3, 1])]:
                rows = self.invoke('ac4', b''.join(map(frame, counters)))
                self.assertEqual([r['resampler_phase'] for r in rows], phases)
                self.assertEqual([r['base_samples'] for r in rows], [lengths[p] for p in phases])

    def test_ac4_presentation_routes_and_payload_boundaries(self):
        # Two presentations share group 0. Group 1 signals an object and OAMD.
        data = bytes.fromhex('ac4000328014e802f4000044df000405bfd634abc0c758100200602001008001'
                             '234567890006200000b801009abc0006200000b80100')
        first, second = self.invoke('ac4-toc', data * 2)
        self.assertEqual((first['toc_bytes'], second['offset']), (27, len(data)))
        self.assertEqual([(p['id'], p['groups'], p['presentation_substream'], p['enabled'])
                          for p in first['programs']], [(1, [0, 1], 0, True), (2, [0], 1, False)])
        channels, objects = first['groups']
        bed, = channels['audio']
        source, = objects['audio']
        self.assertEqual((bed['substream_index'], bed['channel_mode'], bed['channel_count'],
                          bed['original_channel_count']), (2, 12, 12, 8))
        self.assertEqual((objects['oamd_substream'], source['substream_index'], source['object_count']), (3, 4, 1))
        self.assertEqual([(s['byte_offset'], s['byte_count']) for s in first['substreams']],
                         [(31, 2), (33, 3), (36, 8), (44, 2), (46, 8)])
        self.assertEqual([(s['audio_offset'], s['audio_bytes']) for s in first['substreams'] if 'audio_offset' in s],
                         [(38, 3), (48, 3)])
        bad = bytearray(data)
        bad[47] = 0x10
        self.assertEqual(self.invoke('ac4', bad)[0]['presentations'], 2)
        rejected = self.invoke('ac4-toc', data + bad, reject=True)
        self.assertEqual(json.loads(rejected.stdout), first)
        self.assertIn(f'byte {len(data)}:'.encode(), rejected.stderr)

    def test_mpegh_scene_and_frame_association(self):
        # Synthetic CPE configuration and an external MAE scene. The frame
        # payloads carry the independence bit only, with no audio reference.
        data = bytes.fromhex('c001a528070b190080020200680dc1c084d80c06000111c0248008e14802a060480180480100')
        sync, cfg, asi, trim, first, second = self.invoke('mpegh', data)
        self.assertEqual((sync['type'], cfg['offset'], asi['offset'], trim['type']), (6, 3, 12, 17))
        c = cfg['config']
        self.assertEqual((c['profile_level'], c['sample_rate'], c['reference_layout']['cicp'],
                          c['groups'][0]['signals'], c['elements']), (11, 48000, 2, 2, 1))
        group, = asi['scene']['groups']
        preset, = asi['scene']['presets']
        self.assertEqual((asi['scene']['id'], group['id'], group['members']), (7, 4, [0, 1]))
        self.assertNotIn('position_limits', group)
        self.assertNotIn('downmixes', preset)
        self.assertEqual((preset['id'], preset['kind'], preset['conditions']),
                         (2, 7, [dict(reference_id=4, on=True, disable_gain=False, disable_position=True)]))
        self.assertEqual([f['independent'] for f in (first, second)], [True, False])
        self.assertEqual(first['truncation'], {'active': True, 'from_begin': True, 'samples': 96})
        self.assertNotIn('truncation', second)
        for frame in (first, second):
            self.assertEqual((frame['config_offset'], frame['scene_offset']), (3, 12))
        wrong_label = self.invoke('mpegh', bytes.fromhex('28070b190080020200500180'), reject=True)
        self.assertIn(b'byte 9:', wrong_label.stderr)
        self.assertEqual(len(wrong_label.stdout.splitlines()), 1)
        self.invoke('mpegh', data[:first['offset']], reject=True)  # Pending truncation at EOF.
        self.invoke('mpegh', bytes.fromhex('28020b19'), reject=True)

    def test_mpegh_preset_controls(self):
        # Two mono groups share switch 23. Data set 8 identifies the base
        # switch condition and supplies three independent downmix choices.
        data = bytes.fromhex('28090b190042000008000068308124b252d533dd500202c59296a99eea8010'
                             '21bc14962c072102ff2d8a7b46000378ef82c500c0000061b86012600080')
        _, asi = self.invoke('mpegh', data)
        scene = asi['scene']
        switch, = scene['switch_groups']
        self.assertEqual(switch, dict(id=23, members=[36, 88], default_group=88, allow_on_off=True, default_on=False))
        self.assertEqual([g['id'] for g in scene['groups']], switch['members'])
        for group in scene['groups']:
            self.assertEqual(group['gain_limits'], (53 << 5) | 8)
            self.assertEqual(group['position_limits'],
                             (73 << 25) | (37 << 18) | (21 << 13) | (9 << 8) | (9 << 4) | 14)
        preset, = scene['presets']
        self.assertEqual(preset['conditions'], [dict(reference_id=23, switch_group=True, on=True,
                                                     disable_gain=True, disable_position=False,
                                                     gain=203, position=(138 << 10) | (30 << 4) | 13)])
        self.assertEqual(preset['downmixes'], [
            dict(id=95, conditions=[dict(reference_id=88, on=True, disable_gain=False,
                                         disable_position=True, gain=0, position=0)]),
            dict(id=3, conditions=[dict(reference_id=23, switch_group=True, on=False)]),
            dict(id=12, conditions=[dict(reference_id=36, on=True, disable_gain=True, disable_position=False)]),
        ])
        invalid = bytearray(data)
        invalid[49] ^= 8  # Downmix 95 now targets absent group 89.
        self.invoke('mpegh', invalid, reject=True)

    def test_mpegh_preroll_offsets(self):
        data = bytes.fromhex('28090b19008002166020004810c1d216320100042cc04001200050002b')
        _, frame = self.invoke('mpegh', data)
        self.assertEqual(frame['preroll'], {
            'config_bit_offset': 15, 'config_bytes': 9, 'apply_crossfade': True,
            'frames': [{'bit_offset': 107, 'bytes': 2, 'independent': True}]})
        self.invoke('mpegh', bytes.fromhex('28090b19008002166020004806c0812000380b'), reject=True)

    def test_mpegh_earcon_extraction(self):
        # Stereo IDs 37 and 5, dynamic attenuation. Signed sample data
        # starts at bit 45 of the label-2049 PACTYP_PCMDATA payload.
        stereo = bytes.fromhex('e19ff8000037f807034ab0010ab008e1bff8000037f8060218c942aec0'
                               'e15ff8000037f8028000e1dff8000037f81602942b0000240003fff8'
                               '000ffff8000091a5d4cab3c0')
        mono = bytes.fromhex('e19ff8000037f8040100b010e1bff8000037f8060018c01759e0e15ff800'
                             '0037f8028000e1dff8000037f80e000000160003fffc00000005fffc')
        config = bytes.fromhex('28070b190080020200')
        frame = bytes.fromhex('480180')
        trim = bytes.fromhex('e14802a060')
        combined = config + trim + stereo + frame
        packets = self.invoke('mpegh', combined)
        self.assertEqual(packets[-1]['truncation']['samples'], 96)
        self.assertEqual(packets[-3]['truncation']['samples'], 0)
        self.assertNotIn('config_offset', packets[-3])
        a, b = self.invoke('mpegh-earcon', combined + mono + frame)
        self.assertEqual((a['signal_ids'], a['speakers'], a['attenuation_code']), ([37, 5], [0, 1], 96))
        self.assertEqual((a['frames'], b['frames'], b['speakers']), (4, 5, [2]))
        self.assertEqual(combined[a['data_offset']:], stereo[39:] + frame)

        def extract(data):
            self.src.write_bytes(data)
            return subprocess.run([TOOL, 'extract', 'mpegh-earcon', self.src, self.dst],
                                  capture_output=True, timeout=15)

        for data in (config + frame, combined + mono + frame, combined + stereo[:-1]):
            self.assertEqual(extract(data).returncode, 1)
            self.assertFalse(self.dst.exists())
        result = extract(combined + stereo + frame)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(json.loads(result.stdout), dict(format='s16le', sample_rate=48000,
                                                        channels=2, frames=8, sequences=2))
        expected = struct.pack('<8h', -32768, 32767, 1, -1, 0, 0x1234, -0x4567, 0x5678) * 2
        self.assertEqual(self.dst.read_bytes(), expected)
        self.assertEqual(extract(mono).returncode, 1)
        self.assertEqual(self.dst.read_bytes(), expected)

    def test_express_initialization_and_chunks(self):
        # Different high nibbles exercise the two 20-bit little-endian rates.
        init = bytearray(wrap(subwoofer(96) + tonal(5), flags=0x0c))
        init[47] = 0x25
        init[50:52] = struct.pack('<H', 0x3412)
        sync = wrap(content(), init=1, static=False)
        continuation = wrap(content(), init=0, static=False)
        ecs = chunk(11, '0' * 40)
        multi = wrap(ecs + content(), flags=0x54)
        both = wrap(ecs + content(), flags=0x74)
        damaged = bytearray(multi)
        damaged[-1] ^= 1
        frames = self.invoke('dts', init + sync + continuation + multi + both + damaged)
        first, sync, inherited, mixing, stereo, bad = [row['assets'][0]['lbr'] for row in frames]
        self.assertEqual((first['original_bitrate'], first['scaled_bitrate']), (384000, 0x23412))
        self.assertEqual((first['major'], first['minor'], first['speaker_mask']), (8, 1, 15))
        self.assertEqual((first['sample_rate'], first['bandwidth'], first['samples']), (48000, '1/3', 6144))
        self.assertEqual((first['declared_bits'], first['lfe_bytes']), (24, 76))
        self.assertEqual(sync, {'header': 'sync', 'ecs_bytes': 0, 'lfe_bytes': 52})
        self.assertEqual(inherited, {'header': 'continuation', 'ecs_bytes': 0, 'lfe_bytes': 52})
        self.assertEqual((mixing['stereo_downmix'], mixing['multichannel_downmix'], mixing['ecs_bytes']),
                         (False, True, 5))
        self.assertTrue(stereo['stereo_downmix'] and stereo['multichannel_downmix'])
        self.assertEqual(bad['chunk_error'], 'invalid_dts_lbr_checksum')
        self.assertNotIn('ecs_bytes', bad)
        self.assertNotIn('lfe_bytes', bad)
        # Table 9-38 coefficient branch: 5.1 leaves one scale, which the
        # printed syntax takes as the LFE scale. Values are only reported.
        self.assertEqual(mixing['ecs_downmix'], {
            'contributor_a': 0, 'contributor_b': 0, 'contribution_db': [-200] * 4,
            'scaling': 'shared', 'scaling_db': [-200], 'lfe_scaling_db': -200})
        self.assertNotIn('ecs_downmix', stereo)

        # Coefficients change per frame. Continuations keep the flags of
        # the last initialization header. B=6 is the first absent index.
        from fixtures.dts_lbr_downmix import coefficients as coded

        first = wrap(coded(3, 5, (1, 7, 13, 41), (8,)) + content(), flags=0x54)
        second = wrap(coded(4, 6, (42, 61, 0, 2), (31,)) + content(), flags=0x54, init=0, static=False)
        wrong = wrap(coded(0, 0, (62, 0, 0, 0), (0,)) + content(), flags=0x54, init=0, static=False)
        rows = [row['assets'][0]['lbr']['ecs_downmix'] for row in self.invoke('dts', first + second + wrong)]
        self.assertEqual(rows[0], {'contributor_a': 3, 'contributor_b': 5, 'contribution_db': [0, -3, -6, -20],
                                   'scaling': 'shared', 'scaling_db': [-3.5], 'lfe_scaling_db': -3.5})
        self.assertEqual((rows[1]['contributor_b'], rows[1]['contribution_db'], rows[1]['scaling_db']),
                         (None, [-21, -40, -200, -0.5], [-15]))
        self.assertEqual(rows[2], {'error': 'invalid_dts_lbr_downmix_contribution'})

        # A 7.1 asset carries three distinct scaling codes in the Table 9-38 reading.
        payload = coded(3, 5, (32, 55, 41, 61), (31, 0, 2)) + subwoofer() + tonal(7)
        frame, = self.invoke('dts', wrap(payload, groups=0x4f, flags=0x54))
        self.assertEqual(frame['assets'][0]['channels'], 8)
        self.assertEqual(frame['assets'][0]['lbr']['ecs_downmix'], {
            'contributor_a': 3, 'contributor_b': 5, 'contribution_db': [-15.5, -34, -20, -40],
            'scaling': 'per_channel', 'scaling_db': [-15, -200, -0.5], 'lfe_scaling_db': -0.5})

        # USE_LFE and the speaker mask disagree. The last scale has no reliable LFE identity.
        dry, conflict = self.invoke('dts', wrap(ecs + tonal(5), groups=7, flags=0x54)
                                         + wrap(ecs + tonal(5), groups=7, flags=0x56))
        self.assertNotIn('lfe_scaling_db', dry['assets'][0]['lbr']['ecs_downmix'])
        self.assertEqual(conflict['assets'][0]['lbr']['ecs_downmix'], {'error': 'invalid_dts_lbr_lfe_flag'})

    def test_express_downmix_asset_identity(self):
        def units(init):
            coefficients = wrap(bytes.fromhex('0b 05 00 00 00 00 1c') + content(), flags=0x54, init=init)
            return embedded_unit(init=init), coefficients

        def scales(stream):
            return [{a['index']: a['lbr']['ecs_downmix']['scaling_db'] for a in row['assets']
                     if 'ecs_downmix' in a['lbr']} for row in self.invoke('dts', stream)]

        # Both ECS types are present. Asset 1 moves from the first slot to the second.
        stream = multiplex(units(2)) + multiplex(units(1), order=(0, 1)) + multiplex(units(0), order=(0, 1))
        self.assertEqual(scales(stream), [{1: [-3]}] * 3)

        # All four ExSS layers use local ID 0. Only the top layer carries coefficients.
        def chain(init):
            stereo, multi = units(init)
            return b''.join(substream((lbr(unit),), (None,), (1,) * (i + 1), channels=(6,), ticks=4096)
                            for i, unit in enumerate((stereo, stereo, stereo, multi)))

        self.assertEqual(scales(chain(2) + chain(1)), [{24: [-3]}] * 2)

    def test_native_xll_bed(self):
        subprocess.run([GENERATOR, self.src.parent], check=True)
        def decode(name, *opts):
            return subprocess.run([TOOL, 'decode', 'dts-xll', self.src.parent / name, self.dst, *opts],
                                  capture_output=True, timeout=15)

        for name in ('core.dts', 'd4-history.dts'):
            # The latter has two complete frames before the first Core residual.
            result = decode(name)
            self.assertEqual(result.returncode, 1)
            self.assertFalse(result.stdout or self.dst.exists())

        result = decode('d4-mixed.dts', '--preroll', '1')
        self.assertEqual(result.returncode, 0, result.stderr)
        report = json.loads(result.stdout)
        self.assertEqual((report['backend_profile'], report['frames'], report['height_units'],
                          report['preroll_units'], report['fallback_units']), ('native_xll_bed', 512, 0, 1, 0))
        self.assertEqual(report['speakers'], ['FL', 'FR', 'FC', 'LFE', 'Lss', 'Rss', 'Lsr', 'Rsr'])
        expected = [(-1 if i % 2 else 1) * (1301 * c + i) / 2**23
                    for i in range(512) for c in (2, 3, 1, 4, 5, 6, 7, 8)]
        self.assertEqual(self.dst.read_bytes(), struct.pack('<4096f', *expected))

    def test_standalone_xll_continuity(self):
        subprocess.run([GENERATOR, self.src.parent], check=True)
        stereo = (0, 1)
        cases = [('stereo', stereo, 1, 512, (), (), (0,)),
                 ('96', stereo, 3, 1024, (), (), (0, 1)),
                 ('delay', (1, 2, 0, 5, 3, 4), 3, 512, (0,), (), (0, 1)),
                 ('switch', (1, 2, 0, 3, 6, 7, 4, 5), 8, 512, (1, 4, 5), (2, 6), (0, 1, 2, 3, 5, 6, 7))]
        for name, order, count, frames, muted, faded, cuts in cases:
            src = self.src.parent / f'xll-{name}.dts'
            reference = xll_ramps(order, count, frames, muted, faded)
            for start in cuts:
                with self.subTest(source=name, preroll=start):
                    args = ('--preroll', str(start)) if start else ()
                    output = subprocess.check_output([TOOL, 'decode', 'dts-xll', src, self.dst, *args])
                    pcm = self.dst.read_bytes()
                    self.dst.unlink()
                    info = json.loads(output)
                    self.assertEqual((info['sample_rate'], info['channels'], info['frames'], info['fallback_units']),
                                     (frames * 48000 // 512, len(order), (count - start) * frames, 0))
                    self.assertEqual((info['access_units'], info.get('preroll_units', 0)), (count - start, start))
                    self.assertEqual((info['xll_muted_units'], info['xll_fade_in_units']),
                                     (sum(i >= start for i in muted), sum(i >= start for i in faded)))
                    self.assertTrue(pcm == reference[start * frames * len(order) * 4:],
                                    'XLL ramp, mute or fade differs from the authored signal')

    def test_standalone_xll_rollback(self):
        subprocess.run([GENERATOR, self.src.parent], check=True)
        delayed = (self.src.parent / 'xll-delay.dts').read_bytes()
        switched = (self.src.parent / 'xll-switch.dts').read_bytes()
        waiting = delayed[:self.invoke('dts', delayed)[0]['bytes']]
        # Only the preroll contains a playable AU. The exported AU changes ID.
        transition = switched[:self.invoke('dts', switched)[2]['offset']]
        for name, data, skip in [('waiting', waiting, 0), ('only preroll', transition, 1),
                                 ('truncated last AU', switched[:-1], 0),
                                 ('missing core', (self.src.parent / 'xll-residual.dts').read_bytes(), 0)]:
            with self.subTest(case=name):
                self.src.write_bytes(data)
                result = subprocess.run([TOOL, 'decode', 'dts-xll', self.src, self.dst,
                                         '--preroll', str(skip)], capture_output=True)
                self.assertEqual(result.returncode, 1, result.stderr)
                self.assertFalse(result.stdout or self.dst.exists())

    def test_hd_extension_and_compatibility_inspection(self):
        subprocess.run([GENERATOR, self.src.parent], check=True)
        data = (self.src.parent / 'd0.dts').read_bytes()
        rows = self.invoke('dts', data)
        first, second = [row['assets'][0]['hd_mode1_v1'] for row in rows]
        self.assertEqual((first['object_segments'], first['height_segments']), (4, 2))
        self.assertEqual(first['height_codes'], [61] * 4)
        self.assertEqual(first['points'][0]['fold_codes'], [58, 46, 46, 0, 0, 0, 0, 0])
        self.assertEqual(second['points'][0]['azimuth_code'], 47)
        damaged = bytearray(data)
        damaged[rows[1]['offset'] - 1] ^= 1
        bad, good = self.invoke('dts', damaged)
        self.assertEqual(bad['assets'][0]['hd_mode1_v1'], {'error': 'invalid_dts_hd_object_padding'})
        self.assertEqual(good, rows[1])
        for filename, channels, fold in [('d0-51.dts', 6, 'explicit'), ('d1-position.dts', 8, 'position')]:
            stream = (self.src.parent / filename).read_bytes()
            first, following = self.invoke('dts', stream)
            asset = first['assets'][0]
            self.assertEqual(asset['xll_speaker_mask'], 0x3f if channels == 6 else 0x7a7)
            extension = asset['hd_objects_v1']
            self.assertEqual((extension['reference_channels'], extension['hd_fold']), (channels, fold))
            if channels == 6:
                self.assertNotIn('height_codes', extension)
                self.assertEqual(extension['points'][0]['fold_codes'], [58, 46, 46, 0, 0, 0])
            else:
                self.assertNotIn('fold_codes', extension['points'][0])
                self.assertAlmostEqual(extension['points'][0]['target_gains'][1], 0.915177954699, places=10)
            damaged = bytearray(stream)
            damaged[following['offset'] - 1] ^= 1
            bad, good = self.invoke('dts', damaged)
            self.assertEqual(bad['assets'][0]['hd_objects_v1'], {'error': 'invalid_dts_hd_object_padding'})
            self.assertEqual(following, good)

    def test_hd_source_counts_and_gain_provenance(self):
        subprocess.run([GENERATOR, self.src.parent], check=True)

        def read(name):
            stream = (self.src.parent / name).read_bytes()
            return [au['assets'][0]['hd_objects_v1'] for au in self.invoke('dts', stream)]

        for frame in read('d0-lcr.dts'):
            self.assertEqual((frame['hd_declarations'], frame['hd_position_mask']), (1, 0))
            self.assertEqual([point['component_gains'] for point in frame['points']],
                             [[int(c == i) for c in range(8)] for i in range(3)])
        first, last = read('d4-mixed.dts')
        for frame in (first, last):
            self.assertEqual((frame['hd_declarations'], frame['hd_position_mask']), (5, 18))
            self.assertEqual([p['index'] for p in frame['points'] if 'target_gains' in p], [1, 4])
            self.assertEqual([p['index'] for p in frame['points'] if 'fold_codes' in p], [0, 2, 3])
        self.assertAlmostEqual(first['points'][4]['target_gains'][2], 0.915177954699, places=10)
        self.assertEqual(last['points'][4]['target_gains'][2], 1)

    def test_uhd_object_identity(self):
        subprocess.run([GENERATOR, self.src.parent], check=True)
        coded = (self.src.parent / 'movement.dtsuhd').read_bytes()
        a, b = self.invoke('dts-uhd-objects', coded)
        self.assertEqual((a['start_sample'], b['start_sample'], b['offset']), (0, 512, a['bytes']))
        self.assertEqual([x['signal_id'] for x in a['objects']], [770, 769])
        self.assertTrue(all(s['peak'] > 0 for s in a['signals']))
        first = {x['element_id']: x for x in a['objects']}
        for obj in b['objects']:
            old = first[obj['element_id']]
            self.assertEqual((old['signal_id'], old['points'][0]['gain']),
                             (obj['signal_id'], obj['points'][0]['gain']))
            self.assertGreater(old['points'][0]['xyz'][1], 0)
            self.assertLess(obj['points'][0]['xyz'][1], 0)
        self.invoke('dts-uhd-objects', coded[b['offset']:], reject=True)
        self.invoke('dts-uhd-objects', coded[:-1], reject=True)

    def test_uhd_pbr_loss(self):
        subprocess.run([GENERATOR, self.src.parent], check=True)
        for name in ('objects', 'objects-192000'):
            raw = (self.src.parent / (name + '-pbr.dtsuhd')).read_bytes()
            frames = self.invoke('dts-uhd-objects', raw)
            pos = [r['offset'] for r in frames]
            # AU 3 prefetches AU 4's XLL header. AU 5 completes a frame
            # already in the queue. In either case the next physical sync
            # may be consumed by the prior packet before the probe fails.
            for target, lost in ((4, 4), (4, 12), (6, 4), (6, frames[5]['bytes'])):
                head = pos[target] - lost
                damaged = raw[:head] + raw[pos[target]:]
                rows = self.invoke('dts-uhd-sync', damaged)
                self.assertEqual([(r['offset'], r['skipped_bytes']) for r in rows],
                                 [(pos[i] if i < target else pos[i] - lost,
                                   head - pos[target - 1] if i == target else 0) for i in range(0, 8, 2)])
            # Only eight payload bytes remain from waiting AU 2. The
            # real AU 4 crosses its declared boundary 496 bytes later.
            cut = pos[2] + 52
            rows = self.invoke('dts-uhd-sync', raw[:cut] + raw[pos[4]:])
            self.assertEqual([(r['offset'], r['skipped_bytes']) for r in rows],
                             [(0, 0), (cut, 52), (cut + pos[6] - pos[4], 0)])

    def test_uhd_pbr_timeline(self):
        subprocess.run([GENERATOR, self.src.parent], check=True)
        codec = 'dts-uhd-objects'
        for name, step, lengths in [('objects', 512, (2080,) * 5),
                                    ('objects-192000', 2048, (7012, 7076, 7140, 7328, 7652))]:
            # Logical payloads 3..7 are split across physical AUs 1..7.
            # The last AU contributes just the final four bytes.
            a, b, c, d, e = lengths
            offsets = (None, 8, None, a - 512, b - 12, None, 0, None)
            delays = (None, 2, None, 1, 1, None, 0, None)
            payload = (12, 16, 504, a - 512 + 12, b - 12 + 1024, c - 1024, d + e - 4, 4)
            queued = (0, 8, 512, 12, 1024, 0, e - 4, 0)
            raw = (self.src.parent / (name + '-pbr.dtsuhd')).read_bytes()
            plain = (self.src.parent / (name + '-pbr-reference.dtsuhd')).read_bytes()
            rows, reference = self.invoke(codec, raw), self.invoke(codec, plain)
            self.assertEqual((len(rows), len(reference)), (8, 8))
            # Sync AUs alternate with predictions. The marker and payload
            # refer to the physical AU even while XLL output is delayed.
            syncs = self.invoke('dts-uhd-sync', raw)
            self.assertEqual([(s['offset'], s['frame_bytes'], s['full_channel'], s['sample_rate'],
                               s['sample_count'], s['skipped_bytes']) for s in syncs],
                             [(r['offset'], r['bytes'], False, r['sample_rate'], step, 0) for r in rows[::2]])
            pos = 0
            for i, (row, ref) in enumerate(zip(rows, reference)):
                self.assertNotIn('uhd_pbr', ref)
                self.assertEqual((row['offset'], row['start_sample'], row['samples']), (pos, i * step, step))
                pos += row['bytes']
                self.assertEqual(row['uhd_pbr'], dict(sync_present=offsets[i] is not None,
                    sync_offset_bytes=offsets[i], initial_delay_frames=delays[i], buffer_bytes=131072 if i else None,
                    payload_bytes=payload[i], buffered_bytes=queued[i], muted=i < 3))
                self.assertEqual((row['base_decoded'], row['scene_bound'], row['uhd_waveform_count']),
                                 (i >= 3, i >= 3, 2 if i >= 3 else 0))
                self.assertEqual(row['uhd_objects'], ref['uhd_objects'])
                self.assertEqual((row['dts_active_ids'], row['uhd_presentation_mask']), ([7, 11], 1))
                for field in ('objects', 'signals'):
                    self.assertEqual(row[field], ref[field] if i >= 3 else [])
            self.assertEqual(pos, len(raw))

            # EOF during acquisition is distinct from a playable cut with
            # bytes already queued for a future frame.
            for n in (1, 3):
                end = rows[n]['offset']
                failed = self.invoke(codec, raw[:end], reject=True)
                self.assertIn(f'byte {end}: truncated_dts_uhd_initial_delay', failed.stderr.decode())
            self.assertEqual(self.invoke(codec, raw[:rows[7]['offset']]), rows[:7])

    def test_uhd_group_and_point_activity(self):
        subprocess.run([GENERATOR, self.src.parent], check=True)
        frames = self.invoke('dts-uhd-objects', (self.src.parent / 'groups.dtsuhd').read_bytes())
        self.assertEqual([[obj['object_id'] for obj in row['objects']] for row in frames],
                         [[7, 15], [11, 15], [15], [11]])
        for index, row in enumerate(frames):
            child, parent = row['groups']
            self.assertEqual((parent['id'], parent['static'], parent['members']), (255, True, [224]))
            self.assertEqual((child['id'], child['default_active'], child['active']), (224, False, True))
            self.assertEqual(child['mask'], [1, 2, 0, 1][index])
            self.assertEqual(child['members'], [7, 11] if index < 3 else [11, 7, 15])
        frames = self.invoke('dts-uhd-objects', (self.src.parent / 'point-activity.dtsuhd').read_bytes())
        points = [next(obj['points'] for obj in row['objects']
                       if obj['object_id'] == 7 and obj['source_index'] == 4) for row in frames]
        self.assertEqual([[p['active'] for p in ps] for ps in points],
                         [[True, False, True, True], [False] * 4, [True] * 4])
        self.assertEqual([p['gain'] for p in points[1]], [0] * 4)

    def test_uhd_selectable_programmes(self):
        subprocess.run([GENERATOR, self.src.parent], check=True)
        raw = (self.src.parent / 'presentation-scales.dtsuhd').read_bytes()
        codec, opt = 'dts-uhd-objects', '--dts-uhd-presentation'
        first = self.invoke(codec, raw)
        self.assertEqual(first, self.invoke(codec, raw, options=(opt, '0')))
        second = self.invoke(codec, raw, options=(opt, '1'))
        self.assertEqual([[(o['presentation_index'], o['object_id']) for o in row['objects']]
                          for row in first], [[(0, 7), (1, 15)], [(0, 11), (1, 15)]] * 2)
        for rows, index, mask, signals, code in ((first, 1, 3, [769, 770], 25), (second, 2, 4, [770], 19)):
            self.assertEqual(len(rows), 4)
            for row in rows:
                self.assertEqual((row['uhd_presentation_count'], row['uhd_selectable_mask'],
                                  row['uhd_presentation_index'], row['uhd_presentation_mask'],
                                  row['uhd_waveform_count']), (3, 6, index, mask, 2))
                self.assertEqual([p['signal_id'] for p in row['signals']], signals)
                self.assertEqual(row['presentation_scale']['layouts'][0]['code'], code)
        for opts in ((opt, '2'), (opt, '32'), (opt, '0', opt, '1')):
            self.invoke(codec, raw, options=opts, reject=True)
        self.invoke('dts-uhd', raw, options=(opt, '1'), reject=True)

    def test_uhd_bed_and_layout_mixes(self):
        subprocess.run([GENERATOR, self.src.parent], check=True)
        codec, option = 'dts-uhd-objects', '--dts-bed-order'
        data = (self.src.parent / 'bed-rem.dtsuhd').read_bytes()
        for args in ((), (option, 'strict'), (option, 'guess'), (option, 'mask', option, 'mask')):
            self.invoke(codec, data, options=args, reject=True)
        self.invoke('dts-uhd', data, options=(option, 'mask'), reject=True)
        rows = self.invoke(codec, data, options=(option, 'mask'))
        self.assertEqual(len(rows), 3)
        for au, row in enumerate(rows):
            bed, = row['beds']
            self.assertEqual((row['dts_bed_order'], bed['activity_mask']), ('mask', 15))
            self.assertEqual(bed['speakers'], ['FC', 'FL', 'FR', 'Ls', 'Rs', 'LFE'])
            self.assertEqual(bed['signals'], [s['signal_id'] for s in row['signals'][6:]])
            self.assertEqual([m['begin'] for m in bed['layout_mixes']], [0, 512])
            for tick, mix in enumerate(bed['layout_mixes']):
                self.assertEqual(mix['speakers'], ['FL', 'FR'])
                terms = [t for t in mix['terms'] if t['signal_id'] == 770]
                self.assertEqual(terms, [dict(signal_id=770, output=int(1 <= 2 * au + tick <= 3),
                                              gain=bed['gains'][tick])])
                self.assertFalse(any(t['signal_id'] == 774 for t in mix['terms']))
        raw = (self.src.parent / 'hoa-rem.dtsuhd').read_bytes()
        for row in self.invoke(codec, raw):
            field, = row['hoa']
            self.assertEqual({t['signal_id'] for m in field['layout_mixes'] for t in m['terms']}, {769, 770})

    def test_uhd_exception_smoothing_and_sparse_targets(self):
        subprocess.run([GENERATOR, self.src.parent], check=True)
        for name, key, options in (('bed', 'beds', ('--dts-bed-order', 'mask')), ('hoa', 'hoa', ())):
            with self.subTest(name=name):
                raw = (self.src.parent / f'{name}-smooth.dtsuhd').read_bytes()
                rows = self.invoke('dts-uhd-objects', raw, options=options)
                elements = [row[key][0] for row in rows]
                self.assertEqual([e.get('gain_smoothing', 0) for e in elements], [0.9999, 0.9999, 0])
                # The report gives sparse targets, including the object gain.
                # R still carries a decay in the rendered samples.
                sparse = elements[1]['layout_mixes'][1]
                self.assertEqual((sparse['begin'], sparse['end']), (512, 1024))
                self.assertEqual(sparse['terms'], [dict(signal_id=769, output=0, gain=16423 / 32768)])

    def test_uhd_point_exception_columns_and_shared_waveform(self):
        subprocess.run([GENERATOR, self.src.parent], check=True)
        def inspect(name):
            return self.invoke('dts-uhd-objects', (self.src.parent / name).read_bytes())

        frames = inspect('point-rem.dtsuhd')
        for frame in frames:
            for source in frame['objects']:
                for mix in source['layout_mixes']:
                    for term in mix['terms']:
                        self.assertEqual(term['signal_id'], source['signal_id'])
        self.assertEqual([len(o['layout_mixes'][1]['terms']) for o in frames[1]['objects']], [1, 0])

        # Slot 0 carries the shared stereo exception even during a period
        # in which its own panning point is not active.
        frame = inspect('multipoint-rem-smooth.dtsuhd')[1]
        sources = sorted(frame['objects'], key=lambda o: o['source_index'])
        self.assertFalse(sources[0]['points'][0]['active'])
        self.assertEqual([s['gain_smoothing'] for s in sources], [0.9999] * 5)
        for tick, count in enumerate((2, 1)):
            mixes = [s['layout_mixes'][tick] for s in sources]
            self.assertEqual([len(m['terms']) for m in mixes], [count, 0, 0, 0, 0])
            self.assertEqual({t['signal_id'] for t in mixes[0]['terms']}, {769})

    def test_uhd_point_controls_and_authored_positions(self):
        subprocess.run([GENERATOR, self.src.parent], check=True)
        raw = (self.src.parent / 'enhanced-rem.dtsuhd').read_bytes()
        frames = self.invoke('dts-uhd-objects', raw)
        for frame in frames:
            point, = frame['objects']
            self.assertEqual(point['point_controls'], dict(
                snap_angle=72, arc_cap=False, excluded=['FC'],
                excluded_positions=[dict(azimuth=0, elevation=0)], spreads=[]))
        # The renderer snaps to a speaker. Inspection keeps the authored angle.
        first = frames[0]['objects'][0]['points'][0]
        self.assertAlmostEqual(first['xyz'][0], math.sin(math.radians(-6)))
        raw = (self.src.parent / 'enhanced-arc.dtsuhd').read_bytes()
        frames = self.invoke('dts-uhd-objects', raw)
        point, = frames[1]['objects']
        self.assertEqual(point['point_controls'], dict(
            snap_angle=0, arc_cap=True, excluded=[], excluded_positions=[],
            spreads=[dict(begin=0, end=512, first=18, second=24),
                     dict(begin=512, end=1024, first=90, second=60)]))

    def test_uhd_static_metadata_at_sync_and_prediction(self):
        subprocess.run([GENERATOR, self.src.parent], check=True)
        raw = (self.src.parent / 'static.dtsuhd').read_bytes()
        frames = self.invoke('dts-uhd-objects', raw)
        self.assertEqual([r['sync'] for r in frames], [True, False, True, False, True, False, False])
        self.assertEqual([r['uhd_static_metadata'] for r in frames], [static_metadata(i) for i in range(7)])
        # Enter at the unchanged sync without an earlier set to reuse.
        cold = self.invoke('dts-uhd-objects', raw[frames[2]['offset']:])
        for i, frame in enumerate(cold[:2]):
            expected, = static_metadata(i)
            expected['update'] = False
            self.assertEqual(frame['uhd_static_metadata'], [expected])

    def test_uhd_authored_object_properties_survive_prediction(self):
        subprocess.run([GENERATOR, self.src.parent], check=True)
        limits = dict(limits_present=True, max_boost_db=12, max_attenuation_db=200,
                      max_azimuth_delta=45, max_elevation_delta=30)
        for name, code, db, interaction in (('interaction', 0, -61, limits), ('loudness', 63, 0, None)):
            raw = (self.src.parent / (name + '.dtsuhd')).read_bytes()
            frames = self.invoke('dts-uhd-objects', raw)
            self.assertEqual([r['sync'] for r in frames], [True, False, False])
            loudness = dict(code=code, integrated_loudness=db, match_replaced=code == 0, match_similar=code == 63)
            for row in frames:
                self.assertEqual(row['uhd_objects'], [dict(object_id=7, presentation_index=0, object_type=6,
                                                          importance=5, loudness=loudness, interaction=interaction)])

    def test_uhd_screen_and_radial_geometry(self):
        subprocess.run([GENERATOR, self.src.parent], check=True)
        raw = (self.src.parent / 'geometry-screen.dtsuhd').read_bytes()
        for frame in self.invoke('dts-uhd-objects', raw):
            point, = frame['objects']
            self.assertEqual(point['point_geometry'], dict(screen=dict(width_azimuth=80, aspect_ratio=1.78), radii=[]))
        raw = (self.src.parent / 'geometry-radial.dtsuhd').read_bytes()
        frames = self.invoke('dts-uhd-objects', raw)
        point, = frames[2]['objects']
        self.assertEqual(point['point_geometry'], dict(
            screen=None, radii=[dict(begin=0, end=512, radius=2, radius_aux=2),
                                dict(begin=512, end=1024, radius=.5, radius_aux=2)]))
        # The direction remains available at the listener's position.
        origin, = frames[0]['objects']
        self.assertEqual(origin['point_geometry']['radii'][0]['radius'], 0)
        self.assertAlmostEqual(origin['points'][0]['xyz'][0], -.5)

    def test_uhd_hoa(self):
        subprocess.run([GENERATOR, self.src.parent], check=True)
        def read(name):
            return self.invoke('dts-uhd-objects', (self.src.parent / name).read_bytes())

        rows = read('hoa-matrix.dtsuhd')
        self.assertEqual([r['hoa'][0]['gains'] for r in rows],
                         [[1, 23170 / 32768], [23170 / 32768, 16423 / 32768], [16423 / 32768, 1]])
        for row in rows:
            field, = row['hoa']
            self.assertEqual((field['object_id'], field['element_id'], field['adapter'], field['order']),
                             (7, 1793, 3, 1))
            self.assertEqual(field['acn_signals'], [s['signal_id'] for s in row['signals'][2:]])
            self.assertEqual([(x['input'], x['acn'], x['coefficient'] * 32768) for x in field['matrix']],
                             [(0, 0, 32846), (0, 1, 46340), (1, 0, 32846), (1, 1, -46340), (1, 3, -32846)])
            self.assertEqual(row['signals'][4]['peak'], 0)
            self.assertGreater(row['signals'][5]['peak'], 0)
        for row in read('hoa-mixed.dtsuhd'):
            point, = row['objects']
            field, = row['hoa']
            self.assertEqual((point['object_id'], point['signal_id']), (11, 769))
            self.assertEqual((field['chunk'], field['first_waveform'], field['waveforms']), (3, 0, 4))
            self.assertEqual(field['acn_signals'], [67329, 67330, 67331, 67332])

    def test_uhd_reference_studio(self):
        subprocess.run([GENERATOR, self.src.parent], check=True)
        raw = (self.src.parent / 'late.dtsuhd').read_bytes()
        codec = 'dts-uhd-objects'
        frames = self.invoke(codec, raw, options=('--dts-uhd-presentation', '2'))
        self.assertEqual(len(frames), 6)
        for row in frames:
            self.assertEqual(row['uhd_studios'], [dict(presentation_index=2, radius_m=8,
                                                        horizontal_angle_deg=50, aspect_ratio=1)])
            self.assertEqual([obj['object_id'] for obj in row['objects']], [9])
        for row in self.invoke(codec, raw):
            self.assertNotIn('uhd_studios', row)

    def test_uhd_new_point_positions(self):
        subprocess.run([GENERATOR, self.src.parent], check=True)
        codec, flag = 'dts-uhd-objects', '--dts-new-points'
        for suffix, rule in (('defaults', 'object-defaults'), ('start', 'point-start')):
            data = (self.src.parent / f'new-points-{suffix}.dtsuhd').read_bytes()
            for opts in ((), (flag, 'strict'), (flag, 'guess'), (flag, rule, flag, rule)):
                self.invoke(codec, data, options=opts, reject=True)
            self.invoke('dts-uhd', data, options=(flag, rule), reject=True)
            frames = self.invoke(codec, data, options=(flag, rule, '--dts-uhd-presentation', '0'))
            self.assertEqual([row['dts_new_points'] for row in frames], [rule] * 4)
            self.assertEqual([len(row['objects']) for row in frames], [5, 7, 7, 7])
            resets = [sorted(o['source_index'] for o in row['objects'] if o.get('reset_gain_history'))
                      for row in frames]
            self.assertEqual(resets, [[3, 4], [5, 6], [], []])
            angle = math.radians(-110 if suffix == 'start' else 0)
            for au, index in ((0, 3), (1, 5)):
                item = next(o for o in frames[au]['objects'] if o['source_index'] == index)
                self.assertEqual((item['element_id'], item['signal_id']), (1793 + index, 770))
                before, first = item['points']
                self.assertEqual((before['sample'], before['active'], before['gain']), (au * 1024, False, 0))
                self.assertEqual((first['sample'], first['active'], first['gain']),
                                 (au * 1024 + 512, True, 23170 / 32768))
                self.assertEqual(before['xyz'], first['xyz'])
            slot = next(o for o in frames[0]['objects'] if o['source_index'] == 3)
            self.assertAlmostEqual(slot['points'][1]['xyz'][0], math.sin(angle))

    def test_uhd_index_conventions(self):
        subprocess.run([GENERATOR, self.src.parent], check=True)
        raw = (self.src.parent / 'index-ambiguous.dtsuhd').read_bytes()
        codec, option = 'dts-uhd-objects', '--dts-source-index'
        self.invoke(codec, raw, reject=True)
        self.invoke(codec, raw, options=(option, 'auto'), reject=True)
        self.invoke('dts-uhd', raw, options=(option, 'count'), reject=True)
        self.invoke(codec, raw, options=(option, 'count', option, 'last-index'), reject=True)
        for mode, slot, axis, angle in (('count', 0, 0, -27), ('last-index', 1, 2, -78)):
            rows = self.invoke(codec, raw, options=(option, mode))
            self.assertEqual([row['start_sample'] for row in rows], [0, 512, 1024])
            for i, row in enumerate(rows):
                self.assertEqual(row['dts_source_index'], mode)
                sources = [o for o in row['objects'] if o['object_id'] == 7]
                self.assertEqual([o['source_index'] for o in sources], [0, 1])
                self.assertEqual(sources[0]['signal_id'], sources[1]['signal_id'])
                self.assertEqual(sources[1]['points'][0]['active'], i < 2)
                self.assertAlmostEqual(sources[slot]['points'][0]['xyz'][axis], math.sin(math.radians(angle)))

    def test_uhd_layout_scales(self):
        subprocess.run([GENERATOR, self.src.parent], check=True)
        frames = self.invoke('dts-uhd-objects', (self.src.parent / 'scales.dtsuhd').read_bytes())
        self.assertEqual(len(frames), 32)
        for mask in range(16):
            a, b = frames[(15 - mask) * 2:][:2]
            self.assertEqual((a['sync'], b['sync']), (True, False))
            self.assertEqual([obj['object_id'] for obj in b['objects']], [11, 7])
            if not mask:
                for row in (a, b):
                    self.assertNotIn('presentation_scale', row)
                continue
            # Select the smallest transmitted layout covering each channel count.
            table = {ch: code for bit, (ch, code) in enumerate([(2, 31), (5, 25), (7, 0), (11, 19)])
                     if mask & (1 << bit)}
            layouts = []
            for ch in (11, 7, 5, 2):
                selected = min((n for n in table if n >= ch), default=None)
                layouts.append(dict(channels=ch, unity=True) if selected is None else
                               dict(channels=ch, code=table[selected], from_channels=selected))
            for row in (a, b):
                self.assertEqual(row['presentation_scale'], dict(applied=False, layouts=layouts))

    def test_dts_reader_lookahead(self):
        core = bytes.fromhex('7ffe8001fc3c3ff0b5e00138') + bytes(1012)
        for count in (32, 33):  # 32 KiB exact EOF and a further full AU.
            data = core * count
            rows = self.invoke('dts', data)
            self.assertEqual([r['offset'] for r in rows], list(range(0, len(data), 1024)))
            result, = self.invoke('dts', data, pack=True)
            self.assertEqual(result['bytes'], count * 2048)
            self.assertEqual(swap(self.dst.read_bytes()[8:1032]), core)
            self.dst.unlink()
        self.invoke('dts-hd', core, pack=True, reject=True)
        self.assertFalse(self.dst.exists())

    def test_hd_object_carriers(self):
        subprocess.run([GENERATOR, self.src.parent], check=True)
        for name in ('d0-lcr.dts', 'd4-mixed.dts'):
            raw = (self.src.parent / name).read_bytes()
            report, = self.invoke('dts-hd', raw, pack=True)
            self.assertEqual((report['access_units'], report['bursts'], report['carrier_channels'],
                              report['carrier_rate_hz']), (2, 2, 8, 192000))
            data = self.dst.read_bytes()
            self.dst.unlink()
            self.assertEqual(len(data), 65536)
            recovered = bytearray()
            for offset in (0, 32768):
                burst = data[offset:offset + 32768]
                length, = struct.unpack_from('<H', burst, 18)
                recovered.extend(swap(burst[20:20 + length]))
                self.assertFalse(any(burst[20 + length:]))
            self.assertEqual(recovered, raw)

    def test_preserve_payload_and_rollback(self):
        for fmt, fixture, pc, period in [('ac3', 'c_api_mono.ac3', 1, 6144),
                                          ('eac3', 'c_api_room.ec3', 21, 24576)]:
            frame = (HERE / fixture).read_bytes()
            data = frame + swap(frame)
            report, = self.invoke(fmt, data, pack=True)
            self.assertEqual((report['access_units'], report['bursts'], report['bytes']), (2, 2, period * 2))
            content = self.dst.read_bytes()
            self.assertEqual(content[:period], content[period:])
            pa, pb, code, length = struct.unpack_from('<4H', content)
            self.assertEqual((pa, pb, code & 31), (0xf872, 0x4e1f, pc))
            self.assertEqual(length, len(frame) * (8 if pc == 1 else 1))
            self.assertEqual(swap(content[8:8+len(frame)]), frame)
            self.invoke(fmt, frame, pack=True, reject=True)
            self.assertEqual(self.dst.read_bytes(), content)
            self.dst.unlink()
            self.invoke(fmt, data + frame[:-1], pack=True, reject=True)
            self.assertFalse(self.dst.exists())
            self.invoke('ac3' if pc == 21 else 'eac3', frame, pack=True, reject=True)
            self.assertFalse(self.dst.exists())

    def test_truehd_flush(self):
        data = stream(49 * 40)
        report, = self.invoke('truehd', data, pack=True)
        self.assertEqual((report['access_units'], report['bursts'], report['carrier_rate_hz'],
                          report['carrier_channels']), (49, 3, 192000, 8))
        content = self.dst.read_bytes()
        self.assertEqual(len(content), 3 * 61440)
        pos = 0
        for i in range(49):
            n = (int.from_bytes(data[pos:pos+2], 'big') & 4095) * 2
            if i % 24 == 0:
                start = (i // 24) * 61440
                self.assertEqual(struct.unpack_from('<4H', content, start), (0xf872, 0x4e1f, 22, 61424))
                self.assertEqual(swap(content[start+28:start+28+n]), data[pos:pos+n])
            pos += n
        self.assertEqual(pos, len(data))
        self.dst.unlink()
        self.invoke('truehd', data[:-1], pack=True, reject=True)
        self.assertFalse(self.dst.exists())


if __name__ == '__main__':
    TOOL = sys.argv.pop(1)
    GENERATOR = sys.argv.pop(1)
    unittest.main()
