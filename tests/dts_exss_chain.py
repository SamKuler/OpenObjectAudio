# SPDX-License-Identifier: Apache-2.0
"""Ordered ExSS mixing on a shared AU clock, TS 102 114 Tables 7-2 and 7-6."""
import argparse
from binascii import crc_hqx
from pathlib import Path
from struct import iter_unpack, pack
import subprocess
import sys
import tempfile
import unittest

from cli_tests import matroska_tracks, wav_payload
from dts_express_container import mkv_entry, movie
from dts_hd_mp4_cli import hd
from dts_mp4_cli import clip, rows
from dts_mp4_fixture import Track
from fixtures.dts_embedded import alignment_parts, asset, bits, core_parts, low_rate_core, multiplex, omit_static, split
from fixtures.dts_mix import Direct, Matrix, mix_au, with_timecode, xll_parts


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

    def decode(self, units, programme=0, *, skip=0, reject=False, mode='dts-mix'):
        src, dest = self.root / 'mix.dts', self.root / 'out.f32'
        src.write_bytes(b''.join(units))
        dest.unlink(missing_ok=True)
        opts = ['--presentation', str(programme)] if mode == 'dts-mix' else []
        if skip:
            opts += ['--preroll', str(skip)]
        result = subprocess.run([args.streams, 'decode', mode, src, dest, *opts],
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

    def test_standalone_xll_activation(self):
        # Local ID 0 in each layer. Leave a complete prefetched frame
        # behind in ExSS 0 and split a new frame in ExSS 1 at byte 8.
        a, b, residual, c = (split(u)[1] for u in self.ma[:4])

        def packet(lower, upper, active, offset=0):
            base = multiplex((asset(b'', kind=17, extra=lower),), order=(0,), masks=(1,), links=(None,))
            other = asset(b'', kind=17, extra=upper, static=False, offset=offset)
            top = substream((other,), (None,), (1 - active, active))
            return base + (omit_static(top) if offset is None else top)

        units = [packet(a + b, c, 0), packet(c, c + a[:8], 1), packet(a, a[8:], 1, None),
                 packet(b, residual, 0), packet(a, c, 1)]
        ids = (0, 8, 8, 0, 8)
        # The ramps in dts_fixture::standalone::waveform are signed Q23.
        expected = b''.join(pack('<f', (-1 if n % 2 else 1) * (1301 * ch + 10000 * number + n) / (1 << 23))
                            for number in (0, 3, 0, 1, 3) for n in range(512) for ch in (1, 2))
        if args.library:
            library = ooa.Library(args.library)
            for mode in ('native_xll_v1', 'native_auto_v1'):
                # Clone both before changing assets and with a split
                # header owned by the new asset. Drop the original reader.
                for skip in (0, 1, 2):
                    with library.dts_reader(presentation=mode, exss_presentation=0) as reader:
                        for u in units[:skip]:
                            reader.preroll(u)
                        tail = b''.join(units[skip:])
                        self.assertEqual(reader.push(tail[:147]), (147, None))
                        clone = reader.clone(19)
                    with clone:
                        pcm = bytearray()
                        for i, f in enumerate(clone.decode(tail[j:j+97] for j in range(147, len(tail), 97)), skip):
                            with f:
                                d, info, scene = f.dts_info(), f.info(), f.copy()
                                self.assertEqual((d.exss_presentation, d.exss_asset), (0, ids[i]))
                                self.assertEqual((info.epoch, info.access_unit, info.start_sample, info.source_byte_offset),
                                                 (19, i - skip, 512 * (i - skip), sum(map(len, units[skip:i]))))
                                for pair in zip(*scene.planes):
                                    pcm.extend(pack('<ff', *pair))
                        self.assertTrue(pcm == expected[skip * 512 * 8:])
        if args.cli:
            src, dest = self.root / 'activation.dts', self.root / 'activation.wav'
            src.write_bytes(b''.join(units))
            schedule = self.root / 'ranges.txt'
            cuts = ((2042, 31), (510, 57), (1022, 83), (0, 15), (510, 57))
            schedule.write_text(''.join(f'{at} {n}\n' for at, n in cuts), encoding='ascii')
            p = subprocess.run([args.cli, 'render', src, '--dts-native-xll', '--presentation', '0',
                                '--target', '2.0', '--ranges', schedule, '--interval', '256', '-o', dest],
                               capture_output=True, text=True)
            self.assertEqual(p.returncode, 0, p.stderr)
            self.assertEqual(wav_payload(dest), b''.join(clip(expected, at, at+n, 2) for at, n in cuts))

    def test_xll_activation_boundaries(self):
        if not args.library:
            self.skipTest('requires Python host')
        library = ooa.Library(args.library)
        a, b, residual = (split(u)[1] for u in self.ma[:3])

        def raw(name, channels, rate=48000):
            from dts_standalone_xll_cli import standalone
            return split(standalone(self.root / name, channels, rate).samples[0])[1]

        def pair(first, second, ticks=512):
            return tuple(multiplex((first, second), order=(0, 1), masks=(mask,), links=(None,), ticks=n)
                         for mask, n in ((1, 512), (2, ticks)))

        full = asset(b'', kind=17, extra=a)
        wide = asset(b'', kind=17, channels=8, extra=raw('xll-switch.dts', 8))
        high = asset(b'', kind=17, rate=96000, extra=raw('xll-96.dts', 2, 96000))
        longer = asset(b'', kind=17, rate=96000, extra=split(hd(self.root / 'ma-96000-ticks-1024.dts').samples[0])[1])
        # Eight feeds in both assets, but the front height pair replaces
        # the rear pair. Use the XLL masks when ExSS omits speaker groups.
        top = raw('xll-top-front.dts', 8)
        heights = asset(b'', kind=17, channels=8, extra=top, speaker_mask=False)
        wrong_mute = asset(b'', kind=17, channels=8, extra=top, stream_id=1)
        for case, (first, changed) in {
                'continuation': pair(full, asset(b'', kind=17, extra=b[8:], offset=None)),
                'short header': pair(full, asset(b'', kind=17, extra=b[:8])),
                'not due': pair(full, asset(b'', kind=17, extra=b, delay=1)),
                'residual': pair(full, asset(b'', kind=17, extra=residual)),
                'Core dependent': pair(full, asset(self.cores[0], kind=21, extra=b)),
                'sample rate': pair(full, high),
                'AU duration': pair(high, longer, ticks=1024),
                'speakers': pair(wide, heights),
                '7.1 mute for 5.1.2': pair(heights, wrong_mute),
        }.items():
            with self.subTest(case=case), library.dts_reader(
                    input_mode='access_unit', presentation='native_auto_v1', exss_presentation=0) as reader:
                reader.preroll(first)
                with self.assertRaises(ooa.Error) as rejected:
                    reader.push(changed)
                self.assertEqual(rejected.exception.status_name, 'unsupported')
                if case in ('speakers', 'sample rate', 'AU duration'):
                    reader.reset(epoch=7)
                    _, frame = reader.push(changed)
                    with frame:
                        self.assertEqual((frame.info().epoch, frame.dts_info().exss_asset), (7, 1))

        # Only the next XLL header reveals its residual, after a valid
        # activation. An adjacent Core belongs to another programme.
        first, changed = pair(full, asset(b'', kind=17, extra=b + residual[:8]))
        _, tail = pair(full, asset(b'', kind=17, extra=residual[8:], offset=None))
        with library.dts_reader(input_mode='access_unit', presentation='native_xll_v1', exss_presentation=0) as reader:
            reader.preroll(first)
            _, frame = reader.push(changed)
            with frame:
                self.assertEqual(frame.dts_info().exss_asset, 1)
            with self.assertRaises(ooa.Error) as rejected:
                reader.push(self.cores[0] + tail)
            diagnostic = rejected.exception.diagnostic
            self.assertEqual((rejected.exception.status_name, diagnostic['byte'], diagnostic['sample']),
                             ('unsupported', len(changed), 512))

        # A returning top layer cannot select its earlier programme
        # by silently inheriting the directory across an absence.
        base = multiplex((full,), order=(0,), masks=(1,), links=(None,))
        upper = substream((asset(b'', kind=17, extra=b, static=False),), (None,), (0, 1))
        with library.dts_reader(input_mode='access_unit', presentation='native_xll_v1', exss_presentation=0) as reader:
            reader.preroll(base + upper)
            reader.preroll(base)
            with self.assertRaises(ooa.Error) as rejected:
                reader.push(base + omit_static(upper))
            self.assertEqual(rejected.exception.status_name, 'unsupported')

    def test_xll_activation_closes_previous_output(self):
        if not args.library:
            self.skipTest('requires Python host')
        library = ooa.Library(args.library)
        a, b = (split(u)[1] for u in self.ma[:2])

        def packet(selected, stream=0, delay=0):
            parts = (asset(b'', kind=17, extra=a[:8] if delay else a, delay=delay, stream_id=stream),
                     asset(b'', kind=17, extra=b, stream_id=stream))
            return multiplex(parts, order=(0, 1), masks=(1 << selected,), links=(None,))

        waiting, ready = packet(0, delay=1), packet(1)
        with library.dts_reader(input_mode='access_unit', presentation='native_xll_v1', exss_presentation=0) as reader:
            # Emitting a mute commits an interval to this particular
            # asset. Another asset's complete frame cannot satisfy it.
            _, frame = reader.push(waiting)
            with frame:
                self.assertTrue(frame.dts_info().xll_muted)
            with self.assertRaises(ooa.Error) as cut:
                reader.push(ready)
            self.assertEqual((cut.exception.status_name, cut.exception.diagnostic['byte']), ('truncated', len(waiting)))
            reader.reset()
            reader.preroll(waiting)
            _, frame = reader.push(ready)
            with frame:
                self.assertEqual(frame.copy().planes[0][0] * (1 << 23), 11301)
            # The new stream has only emitted its transition mute.
            _, frame = reader.push(packet(0, stream=1))
            with frame:
                self.assertTrue(frame.dts_info().xll_muted)
            with self.assertRaises(ooa.Error) as end:
                reader.finish()
            self.assertEqual((end.exception.status_name, end.exception.diagnostic['sample']), ('truncated', 1024))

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
        a, b = self.cores[:2]
        lower = mix_au((a,), (None,), masks=(1,))
        upper = substream((b,), (Direct(49),), (1, 1))
        _, expected = self.decode([mix_au((a, b), (None, Direct(49)))])
        stamp = 123456789
        for gap in (1, 2, 3):
            layer = with_timecode(lower, stamp, gap) + bytes(gap)
            packet = layer + with_timecode(upper, stamp)
            self.assertEqual(self.decode([packet])[1], expected)
            self.decode([layer + with_timecode(upper, stamp + 512)], reject=True)
            self.decode([layer[:-1] + b'\x01' + with_timecode(upper, stamp)], reject=True)
            if args.library:
                lib = ooa.Library(args.library)
                with lib.dts_reader(presentation='native_exss_mix_v1', exss_presentation=0) as reader:
                    frame, = reader.decode([bytes([v]) for v in packet])
                    with frame:
                        self.assertEqual(frame.dts_info().access_unit_bytes, len(packet))

        # Upper-layer ID 0 leaves and returns over midnight. One omitted
        # timestamp still advances the decoder clock by 512 ticks.
        lower = mix_au((a, b), (None, Direct(61, secondary=False)), masks=(3,))
        on = lower + substream((b,), (Direct(61),), (3, 1))
        off = lower + substream((b,), (None,), (3, 0))
        start = 86400 * 48000 - 1024
        plain = [on, off, off, on]
        stamped = [with_timecode(lower, t) + u[len(lower):] if t is not None else u
                   for u, t in zip(plain, (start, None, 0, 512))]
        self.assertEqual(self.decode(stamped)[1], self.decode(plain)[1])
        for i in (1, 2, 3):
            jumped = list(stamped)
            jumped[i] = with_timecode(lower, 1024) + plain[i][len(lower):]
            self.decode(jumped[:3])
            self.decode(jumped, reject=True)

    def test_split_core_return_clock(self):
        # ID 8 returns on AU 8 with just its sync word. Its first Core
        # closes on AU 9, while the primary holds the group through AU 11.
        cores = (self.cores * 2)[:12]
        primary = alignment_parts(cores, 4, kind=19, mix=True)
        returning = alignment_parts(cores[::-1], 2, kind=19, mix=True)

        def programme(jump=12, change=12):
            packets = []
            for i, (a, b, c) in enumerate(zip(primary, cores, returning)):
                lower = mix_au((a, b), (None, Direct(61, secondary=False)), masks=(3,))
                upper = substream((c,), (Direct(61),), (3, int(i < 4 or i >= 8)),
                                  pcm_bits=(16 if i >= change else 24,))
                # The sync fragment omits its timecode. The continuation
                # crosses midnight and must still match the AU clock.
                stamp = ((i - 9 + int(i >= jump)) * 512) % (86400 * 48000)
                packets.append((lower if i == 8 else with_timecode(lower, stamp)) + upper)
            return packets

        _, reference = self.decode(programme())
        for skip in (0, 8, 9):
            with self.subTest(preroll=skip):
                self.decode(programme(jump=9), skip=skip, reject=True)
                self.decode(programme(change=9), skip=skip, reject=True)
                # The following Core is already continuously active. Its
                # header can change even within this same delivery group.
                _, pcm = self.decode(programme(jump=10, change=10), skip=skip)
                self.assertEqual(pcm, reference[skip * 512 * 8:])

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

    def test_inactive_core_checkpoint(self):
        if not args.library:
            self.skipTest('requires Python host')
        # Asset 8 leaves the mix after AU 1. Its next frame starts with
        # four bytes in AU 2. That split must not group the active pair.
        parts = [part for core in self.cores[:4]
                 for part in core_parts(low_rate_core(core, 24000, subframes=2), 2, cuts=(4,), mix=True)]
        units = []
        for i, (a, b, part) in enumerate(zip(self.cores, reversed(self.cores), parts)):
            lower = mix_au((a, b), (None, Direct(61, secondary=False)), masks=(3,))
            upper = substream((part,), (Direct(61),), (3, int(i < 2 or i >= 6)), rates=(24000,))
            units.append(lower + upper)
        _, expected = self.decode(units)
        library = ooa.Library(args.library)
        with library.dts_reader(presentation='native_exss_mix_v1', exss_presentation=0,
                                exss_mix_resample=True, input_mode='access_unit') as reader:
            for packet in units[:2]:
                self.assertEqual(reader.push(packet), (len(packet), None))
            prefix = bytearray(units[2])
            _, first = reader.push(prefix)
            with first:
                self.assertEqual(first.info().sample_count, 1024)
            prefix[:] = bytes(len(prefix))
            clone = reader.clone(47)
        pcm = bytearray()
        with clone:
            for i, frame in enumerate(clone.decode(units[3:]), start=2):
                with frame:
                    info, meta = frame.info(), frame.dts_info()
                    count = 2 if i == 6 else 1
                    self.assertEqual((info.epoch, info.start_sample, info.sample_count), (47, i * 512, count * 512))
                    self.assertEqual((info.source_byte_offset, meta.access_unit_bytes),
                                     (sum(map(len, units[:i])), sum(map(len, units[i:i + count]))))
                    self.assertEqual((meta.exss_asset_mask, meta.exss_mix_lookahead_samples),
                                     (0x103, 80) if i == 6 else (3, 0))
                    pcm.extend(b''.join(pack('<ff', *pair) for pair in zip(*frame.copy().planes)))
        self.assertTrue(pcm == expected[1024 * 8:])

    def test_host_mix_segment_boundaries(self):
        if not args.library:
            self.skipTest('requires Python host')
        library = ooa.Library(args.library)
        # The lower pair of Core assets stays active. The 96-kHz asset
        # joins for two independent runs, each one complete Core group.
        primary = alignment_parts(self.cores, 2, kind=19, mix=True)
        high = (self.root / 'xll-96.dts').read_bytes()
        width = len(high) // 3
        masks = (3, 0x103, 3, 0x103)
        units = []
        for i, (a, b) in enumerate(zip(primary, self.cores[1:] + self.cores[:1])):
            lower = mix_au((a, b), (None, Direct(61)), masks=(3,), order=(i % 2, 1 - i % 2))
            start = i % 3 * width
            extra = asset(b'', kind=17, static=False, extra=split(high[start:start + width])[1])
            matrix = Matrix(61, ((0, 61), (61, 0)), mode=1, limit=7)
            upper = substream((extra,), (matrix,), (3, masks[i // 2] >> 8), rates=(96000,), rev2=((103, 139),))
            units.append(lower + upper)
        report, expected = self.decode(units)
        self.assertEqual((report['asset_mask'], report['exss_mix_lookahead_samples']), (0x103, 40))
        opts = dict(presentation='native_exss_mix_v1', exss_presentation=0, exss_mix_resample=True)
        for skip in (0, 3):
            with self.subTest(preroll=skip):
                # Clone with the second group held for lookahead, partway
                # through the next directory. The original owns no bytes
                # after close, including the group with one skipped AU.
                prefix = bytearray(b''.join(units[skip:4]) + units[4][:23])
                offset = 37 + sum(map(len, units[:skip]))
                pcm = bytearray()
                with library.dts_reader(**opts, start_sample=512 * skip, source_byte_offset=offset) as reader:
                    for packet in units[:skip]:
                        reader.preroll(packet)
                    if not skip:
                        first_bytes = len(units[0]) + len(units[1])
                        used, frame = reader.push(prefix)
                        with frame:
                            self.assertEqual(frame.dts_info().exss_asset_mask, 3)
                            pcm.extend(b''.join(pack('<ff', *v) for v in zip(*frame.copy().planes)))
                        self.assertGreaterEqual(used, first_bytes)
                        prefix = prefix[used:]
                    self.assertEqual(reader.push(prefix), (len(prefix), None))
                    prefix[:] = bytes(len(prefix))
                    clone = reader.clone(71)
                with clone:
                    stream = units[4][23:] + b''.join(units[5:])
                    chunks = (stream[i:i + 71] for i in range(0, len(stream), 71))
                    for group, frame in enumerate(clone.decode(chunks), 1):
                        start = max(skip, 2 * group)
                        end = 2 * (group + 1)
                        mask = masks[group]
                        with frame:
                            info, meta, scene = frame.info(), frame.dts_info(), frame.copy()
                            self.assertEqual((info.epoch, info.start_sample, info.access_unit,
                                              info.source_byte_offset, meta.access_unit_bytes, meta.exss_core_aus),
                                             (71, 512 * start, start - skip, 37 + sum(map(len, units[:start])),
                                              sum(map(len, units[start:end])), end - start))
                            self.assertEqual((meta.exss_asset_mask, meta.exss_xll.asset_mask,
                                              meta.exss_drc.rev2_mask, meta.exss_mix_lookahead_samples),
                                             (mask, mask & 256, mask & 256, 40 if mask & 256 else 0))
                            pcm.extend(b''.join(pack('<ff', *v) for v in zip(*scene.planes)))
                self.assertEqual(pcm, expected[512 * skip * 8:])

    def check_mix_error(self, units, first, status='unsupported'):
        # A failure discovered when a group closes belongs to its
        # first active interval, including its physical byte offset.
        if not args.library:
            self.decode(units, reject=True)
            return
        lib = ooa.Library(args.library)
        with lib.dts_reader(input_mode='access_unit', presentation='native_exss_mix_v1',
                            exss_presentation=0) as reader:
            with self.assertRaises(ooa.Error) as failure:
                for frame in reader.decode(units):
                    frame.release()
            error = failure.exception
            self.assertEqual(error.status_name, status)
            where = error.diagnostic
            self.assertEqual((where['access_unit'], where['sample'], where['byte']),
                             (first, first * 512, sum(map(len, units[:first]))))

    def test_ma_reentry_without_local_sync(self):
        # The two residuals are due on AUs 2 and 6. Their first bytes
        # arrive in inactive intervals. Change the Core amplitude so
        # dropping or repeating a synthesis window changes the result.
        ma = tuple(core + unit[len(core):] for core, unit in zip(self.cores, self.ma))
        xll = [split(unit)[1] for unit in ma]
        contributions = ((xll[2][:4], 0, 2), (xll[2][4:12], None, 0), (xll[2][12:], None, 0),
                         (xll[3] + xll[4][:4], 0, 0), (xll[4][4:] + xll[5][:4], len(xll[4])-4, 1),
                         (xll[5][4:] + xll[6][:4], len(xll[5])-4, 1), (xll[6][4:], None, 0), (xll[7], 0, 0))
        masks = (5, 9, 6, 6, 5, 5, 3, 3)
        other = asset(b'', kind=17, static=False, extra=xll[0])
        swap = Matrix(0, ((0, 61), (61, 0)))

        def programme(fault=None, switch=False):
            packets = []
            for i, (payload, offset, delay) in enumerate(contributions):
                # A stream change drops the old prefix. The next sync
                # is due on AU 5 and the Core history stays continuous.
                if switch and i == 4:
                    payload, offset = xll[5][:4], 0
                if fault == 'buffer' and i == 4:
                    # Corrupt the header after its earlier sync prefix.
                    # The next local sync remains valid.
                    payload = payload[:6] + bytes([payload[6] ^ 1]) + payload[7:]
                part = asset(self.cores[i], kind=21, static=False, extra=payload, offset=offset,
                             delay=delay, stream_id=3 if switch and i >= 4 else 0)
                control = swap if i == 6 and fault != 'controls' else None
                mute = Direct(0, secondary=False)
                order = tuple((i+j) % 4 for j in range(4))
                layer = mix_au((other, part, other, other), (None, control, mute, mute),
                               masks=(masks[i],), order=order)
                # One absent stamp across midnight. Check both the gap
                # and the first returning interval against elapsed ticks.
                stamp = ((i-5) * 512 + int(i == fault)) % (86400 * 48000)
                packets.append(layer if i == 5 else with_timecode(layer, stamp))
            return packets

        units = programme()
        _, full = self.decode(ma, mode='dts-xll-core')
        bed = full[:4096] * 2
        switched = b''.join(pack('<ff', right, left) for left, right in iter_unpack('<ff', full[6*4096:]))
        expected = bed + full[2*4096:4*4096] + bed + switched
        # The waiting MA has never been selected. It owns neither the
        # compatible fallback count nor an unfinished delivery at EOF.
        meta, prefix = self.decode(units[:2])
        self.assertEqual((meta['exss_xll']['asset_mask'], meta['fallback_units']), (13, 0))
        self.assertEqual(prefix, bed)
        # Selecting that same incomplete asset before the cut must
        # still close its initial delay before retiring it.
        first = asset(self.cores[0], kind=21, static=False, extra=xll[2][:4], delay=2)
        self.check_mix_error([mix_au((other, first), (None, Direct(0)), masks=(3,)), units[1]], 1, 'truncated')
        self.assertEqual(self.decode(programme(switch=True))[1], expected)
        for skip in (0, 2, 6):
            report, pcm = self.decode(units, skip=skip)
            self.assertEqual(report['fallback_units'], 0)
            self.assertEqual(pcm, expected[skip*4096:])

        for fault in ('buffer', 'controls', 4, 6):
            with self.subTest(fault=fault):
                invalid = programme(fault)
                self.assertEqual(self.decode(invalid[:6])[1], expected[:6*4096])
                self.check_mix_error(invalid, 6)

        if args.library:
            lib = ooa.Library(args.library)
            with lib.dts_reader(input_mode='access_unit', presentation='native_exss_mix_v1',
                                exss_presentation=0, start_sample=-19, source_byte_offset=37) as reader:
                for unit in units[:6]:
                    reader.preroll(unit)
                clone = reader.clone(7)
            with clone:
                pcm = bytearray()
                for i, frame in enumerate(clone.decode(units[6:])):
                    with frame:
                        info, meta = frame.info(), frame.dts_info()
                        self.assertEqual((info.epoch, info.start_sample, info.source_byte_offset),
                                         (7, i*512-19, 37 + sum(map(len, units[6:6+i]))))
                        self.assertEqual((meta.exss_asset, meta.exss_asset_mask, meta.exss_xll.core_mask),
                                         (0, 3, 0))
                        pcm.extend(b''.join(pack('<ff', *row) for row in zip(*frame.copy().planes)))
                self.assertEqual(pcm, switched)

    def test_ma_common_xll_start(self):
        if not args.cli:
            self.skipTest('requires file CLI')
        # The programme selects ID 0 and ID 2 during prefetch. At AU 1
        # IDs 0 and 1 both have a complete frame without a local sync.
        lead = xll_parts(self.ma[:2], kind=17) + xll_parts(self.ma[3:4], kind=17, buffered=False)
        ma = xll_parts(self.ma[1:3]) + xll_parts(self.ma[3:4], buffered=False)
        extra = asset(b'', kind=17, static=False, extra=split(self.ma[0])[1])
        source, target = self.root / 'common.dts', self.root / 'mix.wav'
        for damaged in (False, True):
            units = []
            for i, (a, b) in enumerate(zip(lead, ma)):
                if damaged and not i:
                    b = b[0], b'\x00' + b[1][1:]  # Broken inactive Core sync.
                active = 5 if damaged or not i else 3
                units.append(mix_au((a, b, extra), (None, Direct(0), Direct(0, secondary=False)),
                                    masks=(active,)))
            _, expected = self.decode(units, skip=1)
            for n in (2, 3):
                with self.subTest(damaged=damaged, length=n):
                    source.write_bytes(b''.join(units[:n]))
                    proc = subprocess.run([args.cli, 'render', source, '--dts-native-mix', '--presentation', '0',
                                           '--dts-start-at-xll', '--target', '2.0', '--overwrite', '-o', target],
                                          capture_output=True, text=True)
                    self.assertEqual(proc.returncode, 0, proc.stderr)
                    self.assertEqual(wav_payload(target), expected[:(n-1)*4096])

    def test_ma_reentry_after_split_core(self):
        # Reassemble eight inactive intervals before the next FL residual.
        # The other programme still delivers one AU at a time in the gap.
        shifted = self.ma[2:] + self.ma[:2]
        ma = tuple(core + unit[len(core):] for core, unit in zip(self.cores * 2, shifted * 2))
        _, full = self.decode(ma, mode='dts-xll-core')
        other = asset(b'', kind=17, static=False, extra=split(self.ma[0])[1])
        mute = Direct(0, secondary=False)
        start = mix_au((other, other), (None, mute), masks=(3,))
        bed = full[2*4096:3*4096]
        expected = bed * 9 + full[8*4096:]
        for distance in (2, 4, 8):
            with self.subTest(distance=distance):
                parts = alignment_parts(ma, distance, buffered=True, mix=True)

                def packet(i, part):
                    return mix_au((other, other, part), (None, mute, Direct(0)),
                                  masks=(3 if i < 8 else 5,), order=(i % 3, (i+2) % 3, (i+1) % 3))

                units = [start] + [packet(i, part) for i, part in enumerate(parts)]
                self.assertEqual(self.decode(units[:8])[1], bed * 8)
                for skip in (8, 9, 10):
                    report, pcm = self.decode(units, skip=skip)
                    self.assertEqual(report['fallback_units'], 0)
                    self.assertEqual(pcm, expected[skip*4096:])

                # This late arrival's first fragment has only the sync
                # word. HFLAG in the second fragment requires prior state.
                header, payload = parts[1]
                predicted = bytearray(payload)
                predicted[10-4] |= 1
                for i, bad in ((2, packet(1, (header, predicted))), (5, start)):
                    broken = units[:i] + [bad] + units[i+1:]
                    self.assertEqual(self.decode(broken[:9])[1], bed * 9)
                    self.check_mix_error(broken, 9)

    def test_standalone_mix_prefetch(self):
        # ID 1 sends the start of frame A while still selected. While
        # inactive it completes A, receives all of B, and starts C.
        # The returning primary needs C, then returns as a swapped send.
        a, b, _, c = (split(u)[1] for u in self.ma[:4])
        other = asset(b'', kind=17, static=False, extra=a)
        masks = (3, 5, 5, 6, 5, 3)
        routes = (Direct(0), None, None, None, None, Matrix(0, ((0, 61), (61, 0))))
        high = split(hd(self.root / 'ma-96000.dts').samples[0])[1]
        payloads = ((b + a[:4], 0, 0), (a[4:] + b + c[:4], len(a) - 4, 1),
                    (c[4:12], None, 0), (c[12:] + b[:4], len(c) - 12, 1),
                    (b[4:] + a[:4], len(b) - 4, 1), (a[4:], None, 0))

        def programme(fault=None):
            units = []
            for i, (data, offset, delay) in enumerate(payloads):
                if i == 1 and fault == 'rate':
                    data = a[4:] + high + c[:4]  # Due on the next inactive AU.
                if i == 1 and fault == 'header':
                    data = data[:6] + bytes([data[6] ^ 1]) + data[7:]
                part = asset(b'', kind=17, static=False, extra=data, offset=offset, delay=delay,
                             stream_id=int(i == 2 and fault == 'stream'))
                unit = mix_au((other, part, other), (None, routes[i], Direct(0, secondary=False)),
                              masks=(masks[i],), order=(i % 3, (i + 2) % 3, (i + 1) % 3))
                # Omit the stamp on the AU before midnight.
                stamp = ((i - 3) * 512 + int(fault == i)) % (86400 * 48000)
                units.append(unit if i == 2 else with_timecode(unit, stamp))
            return units

        def sample(au, ch, t):
            return (-1 if t % 2 else 1) * (1301 * ch + au * 10000 + t) / (1 << 23)

        expected = b''.join(pack('<f', sample(au, 3 - ch if i == 5 else ch, t))
                            for i, au in enumerate((1, 0, 0, 3, 0, 0))
                            for t in range(512) for ch in (1, 2))
        units = programme()
        for skip in (0, 2, 3, 5):
            report, actual = self.decode(units, skip=skip)
            self.assertEqual((report['xll_muted_units'], report['xll_fade_in_units']), (0, 0))
            self.assertEqual(actual, expected[skip * 4096:])

        for fault in ('header', 'rate', 'stream', 1, 3):
            with self.subTest(fault=fault):
                broken = programme(fault)
                self.assertEqual(self.decode(broken[:3])[1], expected[:3 * 4096])
                self.check_mix_error(broken, 3)

        if args.library:
            lib = ooa.Library(args.library)
            with lib.dts_reader(input_mode='access_unit', presentation='native_exss_mix_v1',
                                exss_presentation=0) as reader:
                for unit in units[:2]:
                    reader.preroll(unit)
                clone = reader.clone(8)
            with clone:
                result = bytearray()
                for i, frame in enumerate(clone.decode(units[2:]), 2):
                    with frame:
                        meta = frame.dts_info()
                        self.assertEqual((meta.exss_asset_mask, meta.exss_xll.asset_mask), (masks[i], masks[i]))
                        self.assertEqual((meta.exss_xll.muted_mask, meta.exss_xll.fade_in_mask), (0, 0))
                        result.extend(b''.join(pack('<ff', *row) for row in zip(*frame.copy().planes)))
                self.assertEqual(result, expected[2 * 4096:])

    def test_mix_primary_replacement(self):
        # Replace a complete bed at a declared segment boundary. The
        # supplementary XLL at ID 2 retains its send to the opposite side.
        a, b, _, c = (split(u)[1] for u in self.ma[:4])

        def stem(data):
            return asset(b'', kind=17, static=False, extra=data)

        swap = Matrix(61, ((0, 61), (61, 0)))
        left = Direct((61, 0), secondary=False)
        right = Direct((0, 61), secondary=False)
        units = [mix_au((stem(a+b), stem(c), stem(b)), (left, None, swap), masks=(5,)),
                 mix_au((stem(b), stem(c), stem(b)), (None, right, None), masks=(6,), order=(2, 1, 0)),
                 mix_au((stem(c), stem(b), stem(b)), (None, None, None), masks=(5,)),
                 mix_au((stem(c), stem(a), stem(b)), (None, left, None), masks=(6,))]
        # The old bed's prefetched b and previous gain must not reach
        # the next segment. The samples are signed Q23 test ramps.
        def value(number, ch, n):
            return (-1 if n % 2 else 1) * (1301*ch + 10000*number + n)

        expected = b''.join(pack('<f', (value(1, 3-ch, n) + (value(number, ch, n) if ch in keep else 0)) / (1 << 23))
                            for number, keep in ((0, (1,)), (3, (2,)), (3, (1, 2)), (0, (1,)))
                            for n in range(512) for ch in (1, 2))
        for skip in range(4):
            with self.subTest(skip=skip):
                meta, pcm = self.decode(units, skip=skip)
                self.assertEqual((meta['asset_index'], meta['asset_mask']), (1, 7 if skip < 3 else 6))
                self.assertEqual(pcm, expected[skip*4096:])

    def test_mix_role_change(self):
        # The continuous stem (ID 1) changes from a swapped send to a
        # right-only main scale. When it becomes a send again, its matrix
        # starts from the new mapping rather than the previous bed scale.
        a, b, _, c = (split(u)[1] for u in self.ma[:4])
        parts = tuple(asset(b'', kind=17, static=False, extra=signal) for signal in (a, b, c))
        swap = Matrix(61, ((0, 61), (61, 0)))
        right = Direct((0, 61), secondary=False)
        units = [mix_au(parts, (None, swap, None), masks=(3,)),
                 mix_au(parts, (None, right, Direct(61)), masks=(6,)),
                 mix_au(parts, (None, Direct(61), None), masks=(3,))]

        def sample(track, ch, n):
            return (-1 if n % 2 else 1) * (1301*ch + 10000*track + n)

        expected = bytearray()
        for i in range(3):
            for n in range(512):
                for ch in (1, 2):
                    v = sample(3 if i == 1 else 0, ch, n)
                    if i != 1 or ch == 2:
                        v += sample(1, 3-ch if i == 0 else ch, n)
                    expected.extend(pack('<f', v / (1 << 23)))
        for skip in range(3):
            self.assertEqual(self.decode(units, skip=skip)[1], expected[skip*4096:])
        # Neither direction may implicitly reuse a control of the other kind.
        for mask, before in ((6, units[:1]), (3, units[:2])):
            self.decode([*before, mix_au(parts, (None, None, Direct(61)), masks=(mask,))], reject=True)

    def test_mix_primary_lookahead(self):
        if not args.library:
            self.skipTest('requires Python host')
        a, b, _, c = (split(u)[1] for u in self.ma[:4])
        high = (self.root / 'xll-96.dts').read_bytes()
        width = len(high) // 3
        units, reference = [], []
        masks = (5, 6, 5, 6, 6, 5)
        for i, mask in enumerate(masks):
            start = i % 3 * width
            extra = split(high[start:start+width])[1]
            parts = [asset(b'', kind=17, static=False, extra=signal)
                     for signal in (a, c if i != 4 else b, extra)]
            controls = (None, None, Direct(61))
            units.append(mix_au(parts, controls, masks=(mask,), rates=(48000, 48000, 96000)))
            main = parts[0 if mask == 5 else 1]
            reference.append(mix_au((main, parts[2]), (None, controls[2]), masks=(3,), rates=(48000, 96000)))
        _, want = self.decode(reference)
        self.assertEqual(self.decode(units)[1], want)
        if args.cli:
            src = self.root / 'mix.dts'
            result = subprocess.run([args.cli, 'inspect', src, '--dts-native-mix', '--presentation', '0'],
                                    text=True, capture_output=True, check=True)
            records = [r for r in rows(result.stdout) if r['type'] == 'frame']
            self.assertEqual([(r['exss_asset'], r['exss_asset_mask']) for r in records],
                             [(0 if mask == 5 else 1, mask) for mask in masks])
        library = ooa.Library(args.library)
        opts = dict(presentation='native_exss_mix_v1', exss_presentation=0, exss_mix_resample=True,
                    input_mode='access_unit', source_byte_offset=37)
        with library.dts_reader(**opts) as reader:
            self.assertEqual(reader.push(units[0]), (len(units[0]), None))
            clone = reader.clone(9)
        with clone:
            pcm = bytearray()
            delivered = []
            for i, frame in enumerate(clone.decode(units[1:])):
                with frame:
                    info, meta = frame.info(), frame.dts_info()
                    self.assertEqual((info.start_sample, info.source_byte_offset, meta.access_unit_bytes),
                                     (i*512, 37 + sum(map(len, units[:i])), len(units[i])))
                    delivered.append((meta.exss_asset, meta.exss_asset_mask, meta.exss_xll.asset_mask))
                    pcm.extend(b''.join(pack('<ff', *v) for v in zip(*frame.copy().planes)))
            self.assertEqual(delivered, [(0 if mask == 5 else 1, mask, mask) for mask in masks])
            self.assertEqual(pcm, want)

    def test_host_mix_primary_switch(self):
        if not args.library:
            self.skipTest('requires Python host')
        library = ooa.Library(args.library)
        # The primary stream switches while a fresh Core joins. Its
        # silence and fade belong to ID 0 only. The mixed bed is audible.
        data = split((self.root / 'xll-stereo.dts').read_bytes())[1]
        units = []
        for i, core in enumerate(self.cores[:3]):
            main = asset(b'', kind=17, static=False, extra=data, stream_id=int(i > 0))
            parts = (main, core, self.cores[i + 1]) if i else (main, core)
            units.append(mix_au(parts, (None, Direct(61), Matrix(61, ((61, 0), (0, 61)))),
                                masks=(7 if i else 3,)))
        with library.dts_reader(presentation='native_exss_mix_v1', exss_presentation=0) as reader:
            changes = []
            for frame in reader.decode(units):
                with frame:
                    meta = frame.dts_info()
                    self.assertFalse(meta.xll_muted or meta.xll_fade_in)
                    self.assertTrue(all(any(plane) for plane in frame.copy().planes))
                    changes.append((meta.exss_asset_mask, meta.exss_xll.muted_mask, meta.exss_xll.fade_in_mask))
            self.assertEqual(changes, [(3, 0, 0), (7, 1, 0), (7, 0, 1)])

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
