# SPDX-License-Identifier: Apache-2.0
"""Ordered ExSS mixing on a shared AU clock, TS 102 114 Tables 7-2 and 7-6."""
import argparse
from binascii import crc_hqx
from pathlib import Path
from struct import pack
import subprocess
import sys
import tempfile
import unittest

from cli_tests import matroska_tracks, wav_payload
from dts_express_container import mkv_entry, movie
from dts_hd_mp4_cli import hd
from dts_mp4_cli import clip, rows
from dts_mp4_fixture import Track
from fixtures.dts_embedded import alignment_parts, asset, bits, multiplex, omit_static
from fixtures.dts_mix import Direct, Matrix, mix_au


def substream(parts, controls, *programmes, **kwargs):
    """Each presentation lists one local asset mask per substream, lowest first."""
    index = len(programmes[0]) - 1
    # Reuse the short-header writer's descriptors and routing. Table 7-2
    # widens every ExSS mask, then carries asset masks only for active layers.
    raw = mix_au(parts, controls, masks=[p[-1] for p in programmes], **kwargs)
    size = ((int.from_bytes(raw[5:7], 'big') >> 5) & 255) + 1
    payload = raw[size:]
    original = bits((8 * (size - 2), int.from_bytes(raw[:size - 2], 'big')))
    masks = ''.join(bits((index + 1, sum(1 << i for i, mask in enumerate(p) if mask)))
                    for p in programmes)
    masks += ''.join(bits((8, mask)) for p in programmes for mask in p if mask)
    # Short header: 67 bits through frame size, 13 through asset count.
    body = original[67:80] + masks + original[80 + 9 * len(programmes):]
    size = 4 * ((67 + len(body) + 16 + 31) // 32)
    header = original[:40] + bits((2, index), (1, 0), (8, size - 1), (16, size + len(payload) - 1)) + body
    prefix = int(header.ljust((size - 2) * 8, '0'), 2).to_bytes(size - 2, 'big')
    return prefix + pack('>H', crc_hqx(prefix[5:], 0xffff)) + payload


class Substreams(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.root = Path(tmp.name)
        subprocess.run([args.fixture, cls.root], check=True)
        cls.cores = hd(cls.root / 'core-varying.dts', repeat=3).samples[:8]
        cls.ma = hd(cls.root / 'ma-stereo.dts', repeat=2).samples

    def decode(self, units, programme=0, *, skip=0, reject=False):
        src, dest = self.root / 'mix.dts', self.root / 'out.f32'
        src.write_bytes(b''.join(units))
        dest.unlink(missing_ok=True)
        opts = ['--presentation', str(programme)]
        if skip:
            opts += ['--preroll', str(skip)]
        result = subprocess.run([args.streams, 'decode', 'dts-mix', src, dest, *opts],
                                text=True, capture_output=True)
        if reject:
            self.assertEqual(result.returncode, 1, result.stderr)
            self.assertFalse(dest.exists())
            return
        self.assertEqual(result.returncode, 0, result.stderr)
        report, = rows(result.stdout)
        pcm = dest.read_bytes()
        count = len(units) - skip
        self.assertEqual((report['access_units'], report['frames'], report['channels'], len(pcm)),
                         (count, 512 * count, 2, 512 * count * 8))
        return report, pcm

    def test_primary_without_mixing_metadata(self):
        # Only the upper directory enables mixing. Its sparse matrix
        # changes twice before being inherited without a control update.
        matrices = (Matrix(61, ((0, 61), (49, 0)), limit=7), Matrix(0, ((55, 0), (0, 61)), limit=7), None)
        flat, chain = [], []
        for a, b, control in zip(self.cores, self.cores[1:], matrices):
            flat.append(mix_au((a, b), (None, control), drc=(None, 103)))
            main = multiplex([asset(a)], order=(0,), masks=(1,), links=(0,))
            chain.append(main + substream((b,), (control,), (1, 1), drc=(103,)))
        _, reference = self.decode(flat)
        meta, pcm = self.decode(chain)
        self.assertEqual(meta['asset_mask'], 0x101)
        self.assertEqual(meta['exss_drc']['asset_mask'], 0x100)
        self.assertTrue(reference == pcm and any(pcm))

    def test_stage_order(self):
        # Two assets per layer. All layers reuse local ID 0 and 1, and
        # exchange their physical order on successive AUs. Programme 1
        # in the highest directory selects the complete hierarchy.
        for layers in (2, 3, 4):
            with self.subTest(layers=layers):
                count = layers * 2
                flat, chain = [], []
                for i in range(3):
                    audio = tuple(self.cores[(i + j) % len(self.cores)] for j in range(count))
                    controls = [None] + [Direct((49, 55, 61)[(i + j) % 3], secondary=False)
                                         for j in range(1, count)]
                    controls[-1] = Matrix((49, 61), ((0, 61), (55, 0)), limit=4)
                    # Even voices use frame DRC. Odd voices change every
                    # 256 samples, before being summed into later stages.
                    drc = tuple(103 + j + i for j in range(count))
                    rev2 = tuple((139 - j, 121 + i) if j % 2 else None for j in range(count))
                    flat.append(mix_au(audio, controls, masks=((1 << count) - 1,), drc=drc, rev2=rev2))
                    packets = []
                    for ss in range(layers):
                        sl = slice(2 * ss, 2 * ss + 2)
                        masks = ((3,) * (ss + 1),)
                        if ss + 1 == layers:
                            masks = ((1,) * (ss + 1), *masks)
                        packets.append(substream(audio[sl], controls[sl], *masks, order=(i % 2, 1 - i % 2),
                                                 drc=drc[sl], rev2=rev2[sl]))
                    chain.append(b''.join(packets))
                _, reference = self.decode(flat)
                meta, pcm = self.decode(chain, 1)
                lane = sum(1 << (8 * ss) for ss in range(layers))
                self.assertEqual((meta['presentation'], meta['asset_index'], meta['asset_mask']), (1, 0, 3 * lane))
                self.assertEqual(meta['exss_drc']['asset_mask'], 3 * lane)
                self.assertEqual(meta['exss_drc']['rev2_mask'], 2 * lane)
                self.assertTrue(reference == pcm and any(pcm))

    def test_inactive_layer(self):
        flat, chain = [], []
        for a, b, c in zip(self.cores, self.cores[1:], self.cores[2:]):
            flat.append(mix_au((a, c), (None, Direct(61))))
            primary = mix_au((a,), (None,), masks=(1,))
            middle = substream((b,), (Direct(0),), (1, 1))
            upper = substream((c,), (Direct(61),), (1, 0, 1))
            chain.append(primary + middle + upper)
        _, reference = self.decode(flat)
        meta, pcm = self.decode(chain)
        self.assertEqual(meta['asset_mask'], 0x10001)
        self.assertTrue(reference == pcm)

    def test_inherited_static_fields(self):
        # Table 7-2. Both layers declare their directories in AU 0 only.
        # The omitted form mixes like the complete one, after preroll too.
        full, omitted = [], []
        for i, (a, b) in enumerate(zip(self.cores, self.cores[1:])):
            layers = (mix_au((a,), (None,), masks=(1,)), substream((b,), (Direct(49),), (1, 1)))
            full.append(b''.join(layers))
            omitted.append(b''.join(layer if i == 0 else omit_static(layer) for layer in layers))
        keys = ('presentation', 'asset_index', 'asset_mask', 'access_units', 'frames')
        for skip in (0, 1):
            with self.subTest(preroll=skip):
                report, reference = self.decode(full, skip=skip)
                actual, pcm = self.decode(omitted, skip=skip)
                self.assertEqual([actual[k] for k in keys], [report[k] for k in keys])
                self.assertEqual(report['asset_mask'], 0x101)
                self.assertTrue(pcm == reference and any(pcm))
        # Without AU 0 the omitted directories have no reliable predecessor.
        self.decode(omitted[1:], reject=True)

    def test_independent_programmes(self):
        # Both substreams use local asset 0. The upper directory offers
        # a mix and each of its two inputs as independent programmes.
        upper = alignment_parts(self.ma, 4, mix=True)
        packets = [mix_au((a,), (None,), masks=(1,)) +
                   substream((b,), (Direct(61),), (1, 1), (1, 0), (0, 1))
                   for a, b in zip(self.cores, upper)]
        src, out = self.root / 'independent.dts', self.root / 'independent.f32'

        def decode(data, mode, programme=None):
            src.write_bytes(b''.join(data))
            out.unlink(missing_ok=True)
            extra = [] if programme is None else ['--presentation', str(programme)]
            report, = rows(subprocess.check_output(
                [args.streams, 'decode', 'dts-' + mode, src, out, *extra], text=True))
            return report, out.read_bytes()

        for index, mode, reference in ((1, 'core', self.cores), (2, 'xll-core', self.ma)):
            with self.subTest(programme=index):
                _, expected = decode(reference, mode)
                report, actual = decode(packets, mode, index)
                self.assertEqual(report['asset_index'], (index - 1) * 8)
                self.assertTrue(actual == expected)
                if args.library:
                    library = ooa.Library(args.library)
                    presentation = 'native_core_v1' if index == 1 else 'native_xll_core_v1'
                    with library.dts_reader(presentation=presentation, exss_presentation=index) as reader:
                        pcm = bytearray()
                        for frame in reader.decode(packets):
                            with frame:
                                self.assertEqual(frame.dts_info().exss_asset, (index - 1) * 8)
                                for pair in zip(*frame.copy().planes):
                                    pcm.extend(pack('<ff', *pair))
                        self.assertTrue(pcm == expected)

    def test_component_scope(self):
        a, b, c = self.cores[:3]
        lower = mix_au((a,), (None,), masks=(1,))
        middle = bytearray(substream((b,), (Direct(49),), (1, 1)))
        upper = substream((c,), (Direct(61),), (1, 0, 1), (1, 1, 1))
        src = self.root / 'inspect.dts'
        src.write_bytes(lower + middle + upper)
        inspect = [args.streams, 'inspect', 'dts', src]
        record, = rows(subprocess.check_output(inspect, text=True))
        self.assertEqual([a['index'] for a in record['assets']], [0, 8, 16])
        self.assertEqual([p['asset_mask'] for p in record['presentations']], [0x10001, 0x10101])
        # A bad payload may only affect presentations which use that
        # asset. A full inspection checks every physical contribution.
        middle[-len(b)] ^= 1
        chain = lower + middle + upper
        _, baseline = self.decode([mix_au((a, c), (None, Direct(61)))])
        self.assertEqual(self.decode([chain])[1], baseline)
        self.decode([chain], programme=1, reject=True)
        src.write_bytes(chain)
        self.assertNotEqual(subprocess.run(inspect, capture_output=True).returncode, 0)
        middle[-len(b) - 1] ^= 1  # Header CRC remains mandatory even for inactive layers.
        self.decode([lower + middle + upper], reject=True)

    def test_alignment_and_timecode(self):
        def timed(layer, timestamp, gap=0):
            length = ((int.from_bytes(layer[5:7], 'big') >> 5) & 255) + 1
            payload = layer[length:]
            original = bits((8 * (length - 2), int.from_bytes(layer[:length - 2], 'big')))
            length += 8 - gap
            body = original[:43] + bits((8, length - 1), (16, length + len(payload) - 1))
            body += original[67:73] + '1' + bits((36, timestamp)) + original[74:]
            header = int(body.ljust(8 * (length - 2), '0'), 2).to_bytes(length - 2, 'big')
            return header + pack('>H', crc_hqx(header[5:], 0xffff)) + payload

        a, b = self.cores[:2]
        lower = mix_au((a,), (None,), masks=(1,))
        upper = substream((b,), (Direct(49),), (1, 1))
        _, expected = self.decode([mix_au((a, b), (None, Direct(49)))])
        stamp = 123456789
        for gap in (1, 2, 3):
            layer = timed(lower, stamp, gap) + bytes(gap)
            packet = layer + timed(upper, stamp)
            self.assertEqual(self.decode([packet])[1], expected)
            self.decode([layer + timed(upper, stamp + 512)], reject=True)
            self.decode([layer[:-1] + b'\x01' + timed(upper, stamp)], reject=True)
            if args.library:
                lib = ooa.Library(args.library)
                with lib.dts_reader(presentation='native_exss_mix_v1', exss_presentation=0) as reader:
                    frame, = reader.decode([bytes([v]) for v in packet])
                    with frame:
                        self.assertEqual(frame.dts_info().access_unit_bytes, len(packet))

    def split_mix(self):
        main = alignment_parts(self.cores, 4, kind=19, mix=True)
        delayed = alignment_parts(self.ma, 2, buffered=True, mix=True)
        flat, chain = [], []
        for i, (a, b) in enumerate(zip(main, delayed)):
            control = Direct((61, 0, 49, 55)[i % 4])
            flat.append(mix_au((a, b), (None, control)))
            chain.append(mix_au((a,), (None,), masks=(1,)) + substream((b,), (control,), (1, 1)))
        return flat, chain

    def test_mixed_periods(self):
        flat, chain = self.split_mix()
        _, reference = self.decode(flat)
        for skip in (0, 1, 4):
            with self.subTest(skip=skip):
                report, pcm = self.decode(chain, skip=skip)
                self.assertEqual(report['exss_core_max_aus'], 4)
                self.assertEqual(report['exss_xll']['asset_mask'], 0x100)
                self.assertEqual(report['exss_xll']['core_mask'], 0 if skip else 0x100)
                self.assertTrue(pcm == reference[512 * skip * 8:])

    def test_invalid_chain(self):
        a, b = self.cores[:2]
        base = mix_au((a,), (None,), masks=(1,))

        def layer(*masks, **kwargs):
            return substream((b,), (Direct(61),), masks, **kwargs)

        extra = layer(1, 1)
        for name, suffix in (
                ('missing layer', layer(1, 1, 1)),
                ('repeated layer', extra + extra),
                ('lower asset absent', layer(2, 1)),
                ('different duration', layer(1, 1, ticks=1024)),
                ('different clock', layer(1, 1, clock=44100)),
                ('layout conflict', layer(1, 1, layouts=(15,))),
                ('partial header', extra[:7]),
                ('partial asset', extra[:-1])):
            with self.subTest(name=name):
                self.decode([base + suffix], reject=True)

    def test_host_byte_stream(self):
        if not args.library:
            self.skipTest('requires Python host')
        library = ooa.Library(args.library)
        flat, chain = self.split_mix()
        _, expected = self.decode(flat)
        opts = dict(presentation='native_exss_mix_v1', exss_presentation=0, source_byte_offset=37)
        stream = b''.join(chain)
        # Keep two whole AUs, then stop in the third AU between its two
        # ExSS headers. The retained sync prefix must survive a clone.
        base_size = 1 + ((int.from_bytes(chain[2][6:9], 'big') >> 5) & 65535)
        cut = sum(map(len, chain[:2])) + base_size + 3
        with library.dts_reader(**opts) as reader:
            prefix = bytearray(stream[:cut])
            self.assertEqual(reader.push(prefix), (cut, None))
            prefix[:] = bytes(cut)
            clone = reader.clone(7)
        with clone:
            pcm = bytearray()
            chunks = (stream[i:i + 1] for i in range(cut, len(stream)))
            for index, frame in enumerate(clone.decode(chunks)):
                with frame:
                    info, meta, scene = frame.info(), frame.dts_info(), frame.copy()
                    start = index * 4
                    self.assertEqual((info.access_unit, info.source_byte_offset),
                                     (start, 37 + sum(map(len, chain[:start]))))
                    self.assertEqual((meta.exss_asset_mask, meta.exss_core_aus, meta.access_unit_bytes),
                                     (0x101, 4, sum(map(len, chain[start:start + 4]))))
                    for pair in zip(*scene.planes):
                        pcm.extend(pack('<ff', *pair))
            self.assertTrue(pcm == expected)
        with library.dts_reader(**opts) as reader:
            with self.assertRaises(ooa.Error) as short:
                for frame in reader.decode([stream[:-1]]):
                    frame.release()
            self.assertEqual(short.exception.status_name, 'truncated')
            self.assertEqual(short.exception.diagnostic['access_unit'], 7)

    def test_container_timing(self):
        if not args.cli:
            self.skipTest('requires file CLI')
        flat, chain = self.split_mix()
        _, reference = self.decode(flat)
        # Each Matroska lace and MP4 fragment ends on a different AU
        # from the joint four-AU Core boundary.
        laces = tuple(b''.join(chain[i:i + 3]) for i in range(0, 8, 3))
        mkv = matroska_tracks([mkv_entry(2)], [(1, 0, laces, 5_000_000, 'ebml', 85)])
        edits = ((37, 1100), (1711, 1390), (3200, 834))
        config = pack('>IIIBIHB', 48000, 0, 0, 24, 19 << 25 | 31 << 18, 2, 0x80)
        track = Track(tuple(chain), 512, 48000, config, 48000, edits, fourcc=b'dtsh', waveforms=2)
        dest, schedule = self.root / 'out.wav', self.root / 'ranges.txt'

        def invoke(*command):
            p = subprocess.run([args.cli, *command], capture_output=True, text=True)
            self.assertEqual(p.returncode, 0, p.stderr)
            return p.stdout

        for name, data, windows in (
                ('chain.mkv', mkv, ((0, 4096 - 240),)),
                ('chain.mp4', movie(track, movie_clock=48000)[0], edits),
                ('fragments.mp4', movie(track, movie_clock=48000, fragmented=True, fragment_size=3)[0], edits)):
            src = self.root / name
            src.write_bytes(data)
            catalogue, = rows(invoke('tracks', src))
            programme, = catalogue['dts_presentations']
            self.assertEqual((programme['asset_mask'], programme['dts_profile_option']), (0x101, '--dts-native-mix'))
            for skip in (0, 512):
                with self.subTest(container=name, preroll=skip):
                    options = [src, '--dts-native-mix', '--presentation', '0']
                    if skip:
                        options.append('--dts-start-at-xll')
                    result = rows(invoke('inspect', *options))
                    self.assertEqual([(f['start_sample'], f['sample_count'], f['exss_core_aus'])
                                      for f in result if f['type'] == 'frame'],
                                     [(skip, 2048 - skip, 4 - skip // 512), (2048, 2048, 4)])
                    expected = b''.join(clip(reference, max(skip, a), a + n, 2) for a, n in windows)
                    command = ['render', *options, '--target', '2.0', '--overwrite', '-o', dest]
                    invoke(*command)
                    self.assertTrue(wav_payload(dest) == expected)
                    cross = 2048 - skip if len(windows) == 1 else edits[0][1] - max(0, skip - edits[0][0])
                    cuts = ((len(expected) // 8 - 31, 31), (cross - 10, 28), (0, 17), (cross - 10, 28))
                    schedule.write_text(''.join(f'{at} {n}\n' for at, n in cuts), encoding='ascii')
                    invoke(*command, '--ranges', schedule, '--interval', '256')
                    self.assertTrue(wav_payload(dest) == b''.join(clip(expected, a, a + n, 2) for a, n in cuts))

    def test_seek(self):
        if not args.cli:
            self.skipTest('requires file CLI')
        flat, chain = self.split_mix()
        _, reference = self.decode(flat)
        src, dest = self.root / 'chain.dts', self.root / 'chain.wav'
        src.write_bytes(b''.join(chain))
        schedule = self.root / 'ranges.txt'
        for skip, opts in ((0, []), (512, ['--dts-start-at-xll'])):
            cuts = ((4073 - skip, 23), (2041 - skip, 28), (0, 19), (2041 - skip, 28))
            schedule.write_text(''.join(f'{at} {length}\n' for at, length in cuts), encoding='ascii')
            p = subprocess.run([args.cli, 'render', src, '--dts-native-mix', '--presentation', '0', *opts,
                                '--target', '2.0', '--ranges', schedule, '--interval', '256', '--overwrite', '-o', dest],
                               capture_output=True, text=True)
            self.assertEqual(p.returncode, 0, p.stderr)
            expected = b''.join(clip(reference, at + skip, at + skip + n, 2) for at, n in cuts)
            self.assertTrue(wav_payload(dest) == expected)


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('streams', type=Path)
    parser.add_argument('fixture', type=Path)
    parser.add_argument('--cli', type=Path)
    parser.add_argument('--library', type=Path)
    parser.add_argument('--python-dir', type=Path)
    args = parser.parse_args()
    if args.library:
        from python_wrapper_tests import preload_sanitizer
        preload_sanitizer(str(args.library))
        sys.path.insert(0, str(args.python_dir))
        import ooa
    unittest.main(argv=['dts_exss_chain'])
