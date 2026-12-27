# SPDX-License-Identifier: Apache-2.0
"""Native ExSS programmes with independent layouts, clocks and filter histories."""
import argparse
from dataclasses import dataclass, replace
from itertools import accumulate
from pathlib import Path
from struct import iter_unpack, pack
import subprocess
import tempfile
import unittest

from cli_tests import matroska_tracks, wav_payload
from dts_express_container import mkv_entry, movie
from dts_hd_mp4_cli import hd
from dts_mp4_cli import clip, rows
from dts_mp4_fixture import Track, pcm_track
from dts_standalone_xll_cli import standalone
from fixtures.dts_embedded import asset, core_parts, layers, multiplex, split, split_core


@dataclass(frozen=True)
class Programme:
    name: str
    mode: str
    kind: int
    channels: int
    rate: int = 48000

    @property
    def option(self):
        return '--dts-native-' + self.mode

    def encode(self, root, buffered=False):
        path = root / (self.name + '.dts')
        source = standalone(path, self.channels, self.rate) if self.kind == 17 else hd(path)
        return tuple(asset(core, kind=self.kind, channels=self.channels, rate=self.rate,
                           extra=data, offset=offset, delay=buffered)
                     for core, data, offset in layers(source.samples, buffered))


# IDs are indices in ASSETS. Presentation order and physical order both
# differ from ID order. All five programmes span 512 ticks at 48 kHz per AU.
ASSETS = (Programme('core-varying', 'core', 19, 2), Programme('ma-192000', 'xll-core', 21, 2, 192000),
          Programme('xxch-5', 'hra', 20, 8), Programme('xll-96', 'xll', 17, 2, 96000),
          Programme('fixed', 'fixed-heights', 21, 8))
IDS = (3, 4, 1, 0, 2)
EDITS = ((64, 576), (1000, 480))


class Presentations(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.root = Path(tmp.name)
        subprocess.run([args.fixture, cls.root], check=True)
        cls.assets = tuple(zip(*(spec.encode(cls.root) for spec in ASSETS)))
        if args.cli:
            cls.caps, = rows(subprocess.check_output([args.cli, 'capabilities'], text=True))

    def sequence(self, first=0):
        units = []
        masks = [1 << j for j in IDS]
        links = tuple(None if ASSETS[j].kind == 17 else j for j in IDS)
        for i, parts in enumerate(self.assets):
            order = tuple((first + i + n) % len(parts) for n in range(len(parts)))
            units.append(multiplex(parts, order=order, masks=masks, links=links))
        return tuple(units)

    def decode(self, source, mode, *opts, status=0):
        dest = self.root / 'output.f32le'
        result = subprocess.run([args.streams, 'decode', 'dts-' + mode, source, dest, *opts],
                                capture_output=True, text=True)
        self.assertEqual(result.returncode, status, result.stderr)
        if status:
            self.assertFalse(dest.exists())
            self.assertFalse(result.stdout)
            return
        summary, = rows(result.stdout)
        data = dest.read_bytes()
        dest.unlink()
        self.assertTrue(any(data))
        return summary, data

    def test_programme_pcm(self):
        source = self.root / 'programmes.dts'
        source.write_bytes(b''.join(self.sequence()))
        for i, key in enumerate(IDS):
            spec = ASSETS[key]
            with self.subTest(mode=spec.mode):
                expected, pcm = self.decode(self.root / (spec.name + '.dts'), spec.mode)
                opts = ('--presentation', str(i))
                actual, got = self.decode(source, spec.mode, *opts)
                for field in ('frames', 'channels', 'sample_rate', 'speakers', 'backend_profile'):
                    self.assertEqual(actual[field], expected[field])
                self.assertTrue(got == pcm, f'PCM mismatch for asset {key}')
                _, after = self.decode(source, spec.mode, *opts, '--preroll', '1')
                self.assertTrue(after == pcm[512 * (spec.rate // 48000) * 4 * actual['channels']:])
        self.decode(source, 'core', status=1)
        self.decode(source, 'core', '--presentation', '5', status=1)
        self.decode(source, 'core', '--presentation', '0', status=1)  # Standalone XLL.

    def test_spanning_core(self):
        source = self.root / 'span.dts'
        reference = self.root / 'core-reference.dts'
        # The last two streams both carry 2048 samples. One has longer
        # ExSS intervals and the other uses a 48 kHz clock for 24 kHz PCM.
        for distance, rate, code, ticks in ((2, 32000, 3, 512), (4, 44100, 8, 512), (8, 48000, 13, 512),
                                            (2, 48000, 13, 1024), (8, 24000, 12, 512)):
            with self.subTest(distance=distance, rate=rate, ticks=ticks):
                samples = ticks * distance // (2 if rate == 24000 else 1)
                cores = hd(self.root / f'core-span-{samples}.dts').samples
                # Change only SFREQ, leaving the samples and FSIZE intact.
                cores = [c[:8] + bytes([(c[8] & 0xc3) | (code << 2)]) + c[9:] for c in cores]
                reference.write_bytes(b''.join(cores))
                _, expected = self.decode(reference, 'core')
                # At the first cut the decoder knows just the sync word.
                # The second Core uses equally sized pieces and no repeated static fields.
                cuts = (4, *(len(cores[0]) * i // distance for i in range(2, distance)))
                source.write_bytes(b''.join(au for i, c in enumerate(cores)
                                            for au in split_core(c, distance, rate=rate, ticks=ticks,
                                                                 inherit=i == 1, cuts=cuts if i == 0 else None)))
                report, pcm = self.decode(source, 'core')
                self.assertEqual((report['sample_rate'], report['frames'], report['access_units'],
                                  report['core_frames'], report['exss_core_max_aus']),
                                 (rate, 3 * samples, 3 * distance, 3, distance))
                self.assertTrue(pcm == expected)
                entries = rows(subprocess.check_output([args.streams, 'inspect', 'dts', source], text=True))
                self.assertEqual([row['assets'][0]['core_sync_distance'] for row in entries],
                                 ([distance] + [0] * (distance - 1)) * 3)
                summary, primed = self.decode(source, 'core', '--preroll', str(distance))
                self.assertEqual((summary['preroll_units'], summary['access_units'], summary['core_frames']),
                                 (distance, 2 * distance, 2))
                self.assertTrue(primed == expected[samples * 8:])
                self.decode(source, 'core', '--preroll', str(distance - 1), status=1)

    def test_spanning_surround(self):
        # The final four bytes of every Core are spare data. Even a sync
        # pattern there is opaque when the directory marks a continuation.
        raw = self.root / 'core-span-51.dts'
        info, expected = self.decode(raw, 'core')
        self.assertEqual(info['channels'], 6)
        lfe = info['speakers'].index('LFE')
        self.assertTrue(any(frame[lfe] for frame in iter_unpack('<6f', expected)))
        cuts = (4, 8, 12, 256, 512, 1024, 2044)
        source = self.root / 'surround.dts'
        alias = bytes.fromhex('02b09261')
        source.write_bytes(b''.join(au for c in hd(raw).samples
                                    for au in split_core(c[:-4] + alias, 8, cuts=cuts, channels=6, inherit=True)))
        report, actual = self.decode(source, 'core')
        self.assertEqual(report['speakers'], info['speakers'])
        self.assertTrue(actual == expected)
        self.assertTrue(self.decode(source, 'core', '--preroll', '8')[1] == expected[4096 * 24:])

    def test_spanning_selection(self):
        # Asset 0 carries 512 samples per AU. Asset 1 uses variable windows.
        # Both keep continuous filter histories across directory reordering.
        short = hd(self.root / 'core-varying.dts').samples
        spans = (4, 1, 2, 8)
        long = [hd(self.root / f'core-span-{d * 512}.dts').samples[1] if d > 1 else short[1]
                for d in spans]
        parts = [p for c, d in zip(long, spans) for p in core_parts(c, d)]
        short = [short[i % len(short)] for i in range(len(parts))]
        source = self.root / 'varying.dts'
        reference = self.root / 'reference.dts'

        def write(selected):
            source.write_bytes(b''.join(
                multiplex((asset(s), part), order=(i % 2, 1 - i % 2), masks=(2, 1), links=(1, 0))
                for i, (s, part) in enumerate(zip(short, selected))))

        def check(index, cores):
            reference.write_bytes(b''.join(cores))
            _, expected = self.decode(reference, 'core')
            info, pcm = self.decode(source, 'core', '--presentation', str(index))
            self.assertEqual(info['access_units'], len(parts))
            self.assertTrue(pcm == expected)

        write(parts)
        check(0, long)
        check(1, short)
        # An unexpected sync in another programme may not poison this one.
        parts[2] = parts[0]
        write(parts)
        self.decode(source, 'core', '--presentation', '0', status=1)
        check(1, short)

    def test_incomplete_core(self):
        source = self.root / 'incomplete.dts'
        core = hd(self.root / 'core-span-2048.dts').samples[0]
        seq = split_core(core, 4)
        wrong_clock = split_core(core, 4, rate=44100)
        wrong_layout = split_core(core, 4, channels=6)
        invalid = {
            'orphan': seq[1:],
            'early sync': seq[:2] + seq,
            'partial last group': seq + seq[:-1],
            'shorter than FSIZE': split_core(core[:-4], 4, cuts=(128, 256, 384)),
            'larger than FSIZE': split_core(core + bytes(4), 4, cuts=(128, 256, 384)),
            'wrong duration': split_core(core, 2),
            'clock drift': seq[:1] + wrong_clock[1:2] + seq[2:],
            'speaker drift': seq[:1] + wrong_layout[1:2] + seq[2:],
        }
        for name, units in invalid.items():
            with self.subTest(name=name):
                source.write_bytes(b''.join(units))
                self.decode(source, 'core', status=1)

    def test_inactive_or_conflicting_core(self):
        # A single descriptor does not imply that the programme selected it.
        # Reject the error in the sync AU as well as in a continuation.
        source = self.root / 'inactive.dts'
        core = hd(self.root / 'core-span-1024.dts').samples[0]
        parts = core_parts(core, 2)
        for bad in (0, 1):
            for conflict in (False, True):
                units = []
                for i, (desc, data) in enumerate(parts):
                    if i == bad and conflict:
                        # Change the component mask from 0x010 to 0x011.
                        tail = 14 + 1 + (2 if i == 0 else 0)
                        desc = desc[:-tail - 1] + '1' + desc[-tail:]
                    active = int(i != bad or conflict)
                    units.append(multiplex([(desc, data)], order=(0,), masks=(active,), links=(None,)))
                source.write_bytes(b''.join(units))
                for opts in ((), ('--presentation', '0')):
                    with self.subTest(bad=bad, conflict=conflict, opts=opts):
                        self.decode(source, 'core', *opts, status=1)

    def test_split_core_error_origin(self):
        source = self.root / 'broken-frame.dts'
        dest = self.root / 'broken-frame.pcm'
        core = hd(self.root / 'core-span-1024.dts').samples[0]
        first = b''.join(split_core(core, 2))
        # AMODE 10 is detected by the decoder only after reassembly.
        # A second sync during a frame instead invalidates that physical AU.
        unsupported = core[:7] + bytes([core[7] | 2]) + core[8:]
        start, _ = split_core(core, 2, cuts=(4,))
        for suffix, au, offset in ((b''.join(split_core(unsupported, 2)), 2, len(first)),
                                   (start + start, 3, len(first) + len(start))):
            source.write_bytes(first + suffix)
            result = subprocess.run([args.streams, 'decode', 'dts-core', source, dest],
                                    text=True, capture_output=True)
            self.assertEqual(result.returncode, 1)
            self.assertFalse(dest.exists())
            self.assertTrue(result.stderr.startswith(f'byte {offset}:'), result.stderr)
            if args.cli:
                result = subprocess.run([args.cli, 'inspect', source, '--dts-native-core'],
                                        text=True, capture_output=True)
                self.assertEqual(result.returncode, 1)
                issue, = rows(result.stderr.splitlines()[0])
                self.assertEqual((issue['au'], issue['byte'], issue['sample']), (au, offset, 1024))

    def invoke(self, *opts):
        result = subprocess.run([args.cli, *opts], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, (opts, result.stderr))
        return rows(result.stdout)

    def render(self, source, option, *opts):
        dest = self.root / 'out.wav'
        self.invoke('render', source, option, '--adapt-bed', '--target', '2.0', *opts, '-o', dest, '--overwrite')
        return wav_payload(dest)

    def test_local_failures_and_rebinding(self):
        # The second asset's layout and duration remain valid. Its own
        # Core header has the reserved fixed bit set, outside the ExSS CRC.
        a, b, _ = hd(self.root / 'core-varying.dts').samples
        broken = bytearray(b)
        broken[9] |= 16

        def make(second, masks=(2, 1)):
            return multiplex([asset(a), asset(second)], order=(1, 0), masks=masks, links=(1, 0))

        source = self.root / 'selection.dts'
        single = self.root / 'reference.dts'
        single.write_bytes(a * 3)
        _, expected = self.decode(single, 'core')
        for first in (make(broken), make(b, (3, 1)), make(b, (0, 1))):
            source.write_bytes(first * 3)
            self.decode(source, 'core', '--presentation', '0', status=1)
            _, valid = self.decode(source, 'core', '--presentation', '1')
            self.assertTrue(valid == expected)
            if args.cli:
                mkv = self.root / 'failures.mkv'
                mkv.write_bytes(matroska_tracks([mkv_entry(2)], [(1, 0, (first,) * 3, 0, 'fixed', 32)]))
                track, = self.invoke('tracks', mkv)
                bad, good = track['dts_presentations']
                self.assertFalse(bad['codec_supported'])
                self.assertTrue(good['codec_supported'] and track['codec_supported'])
        # Equivalent layouts cannot supply the new Core's synthesis history.
        source.write_bytes(make(b) + make(b, (1, 2)))
        self.decode(source, 'core', '--presentation', '0', '--preroll', '1', status=1)

    def test_xll_asset_and_stream_ids(self):
        a, b, _, c = (split(u)[1] for u in hd(self.root / 'ma-stereo.dts').samples)

        def packet(selected, data, stream, order, offset=0, mapped=False):
            parts = [asset(b'', kind=17, extra=a, stream_id=stream)] * 2
            parts[selected] = asset(b'', kind=17, extra=data, stream_id=stream, offset=offset, speaker_mask=mapped)
            return multiplex(parts, order=order, masks=(1 << selected,), links=(None,))

        # The new ID takes the old descriptor slot. Its first sync skips
        # a preceding tail. A simultaneous stream-ID change later on
        # still requires the ordinary one-AU mute and next-frame fade.
        first = packet(1, a + b[:8], 0, (1, 0))
        second = packet(0, a[-16:] + c + b[:8], 0, (0, 1), 16)
        third = packet(0, b[8:], 0, (1, 0), None)
        # A transition mute needs the incoming ExSS speaker map.
        fourth = packet(1, c, 3, (0, 1), mapped=True)
        fifth = packet(1, b, 3, (1, 0))
        sixth = packet(0, a, 3, (0, 1))
        source = self.root / 'xll-activation.dts'
        source.write_bytes(first + second + third + fourth + fifth + sixth)
        plain = self.root / 'xll-reference.dts'
        plain.write_bytes(b''.join(multiplex([asset(b'', kind=17, extra=x, stream_id=s)],
                                             order=(0,), masks=(1,), links=(None,))
                                   for x, s in ((a, 0), (c, 0), (b, 0), (c, 3), (b, 3), (a, 3))))
        _, expected = self.decode(plain, 'xll')
        for mode in ('xll', 'native-auto'):
            info, got = self.decode(source, mode, '--presentation', '0')
            self.assertEqual((info['asset_index'], info['xll_muted_units'], info['xll_fade_in_units']), (0, 1, 1))
            self.assertTrue(got == expected)
            _, resumed = self.decode(source, mode, '--presentation', '0', '--preroll', '4')
            self.assertTrue(resumed == expected[4 * 512 * 8:])

    def test_separate_core(self):
        # The separate Core supplies a residual only to asset 0. Selecting
        # the independent XLL or in-asset Core must not reuse that signal.
        src = self.root / 'separate.dts'
        outer = hd(self.root / 'ma-192000.dts').samples
        packets = []
        for i, (base, extra, offset) in enumerate(layers(outer)):
            parts = (asset(base, kind=14, rate=192000, extra=extra, offset=offset),
                     self.assets[i][3], self.assets[i][0])
            packets.append(base + multiplex(parts, order=(i, (i + 1) % 3, (i + 2) % 3),
                                              masks=(2, 4, 1), links=(None, 2, 0)))
        src.write_bytes(b''.join(packets))
        for i, key in enumerate((3, 0, 1)):
            spec = ASSETS[key]
            _, expected = self.decode(self.root / (spec.name + '.dts'), spec.mode)
            _, pcm = self.decode(src, spec.mode, '--presentation', str(i))
            self.assertTrue(pcm == expected)
        self.decode(src, 'core', '--presentation', '0', status=1)

    def test_high_mask_bit(self):
        a, b, _ = hd(self.root / 'core-varying.dts').samples
        parts = [asset(a)] * 7 + [asset(b)]
        src = self.root / 'eight.dts'
        src.write_bytes(multiplex(parts, order=range(7, -1, -1), masks=[1 << i for i in range(8)],
                                  links=range(8)))
        ref = self.root / 'eighth.dts'
        ref.write_bytes(b)
        self.assertEqual(self.decode(src, 'core', '--presentation', '7')[1], self.decode(ref, 'core')[1])
        self.decode(src, 'core', '--presentation', '8', status=2)

    def test_crc_scope(self):
        # Put the damaged asset first. Its frame and channel-set headers
        # have their own checksums, independent of the enclosing directory.
        core, extra = split(hd(self.root / 'ma-192000.dts').samples[0])
        good = hd(self.root / 'core-varying.dts').samples[1]
        units = (asset(good), asset(core, kind=21, rate=192000, extra=extra))
        wire = multiplex(units, order=(1, 0), masks=(1, 2), links=(0, 1))
        header = len(wire) - len(units[0][1]) - len(units[1][1])
        source = self.root / 'crc.dts'
        reference = self.root / 'valid.dts'
        reference.write_bytes(good * 3)
        _, expected = self.decode(reference, 'core')
        carrier = self.root / 'reference.iec'
        subprocess.run([args.streams, 'pack', 'dts', reference, carrier], check=True, capture_output=True)
        source.write_bytes(wire * 3)
        self.decode(source, 'xll-core', '--presentation', '1')
        for scope, at in [('directory', header - 1), ('xll', header + len(core) + 10),
                          ('channel set', header + len(core) + 16)]:
            with self.subTest(scope=scope):
                bad = bytearray(wire)
                bad[at] ^= 1
                source.write_bytes(bad * 3)
                self.decode(source, 'xll-core', '--presentation', '1', status=1)
                shared = scope == 'directory'
                selected = self.decode(source, 'core', '--presentation', '0', status=int(shared))
                packed = self.root / (scope + '.iec')
                result = subprocess.run([args.streams, 'pack', 'dts-compatible', source, packed,
                                         '--presentation', '0'], capture_output=True)
                self.assertEqual(result.returncode, int(shared), result.stderr)
                if not shared:
                    self.assertEqual(selected[1], expected)
                    self.assertEqual(packed.read_bytes(), carrier.read_bytes())
                if not args.cli:
                    continue
                mkv = self.root / 'crc.mkv'
                mkv.write_bytes(matroska_tracks([mkv_entry(2)], [(1, 0, (bytes(bad),) * 3, 0, 'fixed', 32)]))
                row, = self.invoke('tracks', mkv)
                self.assertEqual(row['codec_supported'], not shared, row)
                if not shared:
                    valid, broken = row['dts_presentations']
                    self.assertTrue(valid['codec_supported'] and not broken['codec_supported'], row)
                    self.assertTrue(broken['diagnostic']['message'])
                    if self.caps['scene_adapt_bed']:
                        option = '--dts-native-core'
                        self.assertEqual(self.render(mkv, option, '--presentation', '0'), self.render(reference, option))
                for mode, index, reject in [('core', '0', shared), ('xll-core', '1', True)]:
                    opt = '--dts-native-' + mode
                    result = subprocess.run([args.cli, 'inspect', mkv, opt, '--presentation', index],
                                            capture_output=True)
                    self.assertEqual(result.returncode, int(reject), result.stderr)

    def check_track(self, src, index, positions, cuts):
        track = self.invoke('tracks', src)[index]
        self.assertTrue(track['codec_supported'] and track['dts_presentation_required'], track)
        self.assertEqual(len(track['dts_presentations']), len(IDS))
        for i, entry in enumerate(track['dts_presentations']):
            key = IDS[i]
            spec = ASSETS[key]
            with self.subTest(file=src.name, mode=spec.mode):
                self.assertTrue(entry['codec_supported'], entry)
                self.assertEqual((entry['presentation'], entry['asset_index'], entry['sample_rate'],
                                  entry['channels'], entry['dts_profile_option']),
                                 (i, key, spec.rate, 12 if spec.mode == 'fixed-heights' else spec.channels, spec.option))
                opts = ('--stream', str(index), '--presentation', str(i))
                # Coded track selection retains every AU, regardless of edits.
                original = self.root / (spec.name + '.dts')
                _, uncut = self.decode(original, spec.mode)
                _, selected = self.decode(src, spec.mode, '--coded-stream', str(index), '--presentation', str(i))
                self.assertTrue(selected == uncut, 'coded track PCM mismatch')
                info = self.invoke('inspect', src, spec.option, *opts)
                frames = [r for r in info if r['type'] == 'frame']
                self.assertEqual([f['source_byte'] for f in frames], positions)
                scale = spec.rate // 48000
                self.assertEqual([(f['exss_asset'], f['sample_count']) for f in frames], [(key, 512 * scale)] * 3)
                if not self.caps['scene_adapt_bed']:
                    continue
                full = self.render(original, spec.option)
                expected = b''.join(clip(full, a * scale, b * scale, 2) for a, b in cuts)
                self.assertTrue(self.render(src, spec.option, *opts) == expected, 'edited PCM mismatch')
                at = (cuts[0][1] - cuts[0][0] if len(cuts) > 1 else 512) * scale
                reads = [(len(expected) // 8 - 17, 17), (at - 15, 39), (0, 33), (at - 15, 39)]
                schedule = self.root / 'requests.txt'
                schedule.write_text(''.join(f'{a} {n}\n' for a, n in reads), encoding='ascii')
                got = self.render(src, spec.option, *opts, '--ranges', schedule, '--interval', '256')
                self.assertEqual(got, b''.join(clip(expected, a, a + n, 2) for a, n in reads))

    def test_containers(self):
        if not args.cli:
            self.skipTest('requires file CLI')
        units = self.sequence()
        mkv = self.root / 'multi.mkv'
        mkv.write_bytes(matroska_tracks([mkv_entry(2)], [(1, 0, (units[0] + units[1], units[2]),
                                                        5_000_000, 'ebml', 32)]))
        self.check_track(mkv, 0, list(accumulate(map(len, units), initial=0))[:-1], [(0, 1296)])
        # The physical first asset governs ddts, even though programme 0
        # selects a 96 kHz standalone XLL asset in both files.
        for first, fragmented in ((0, False), (1, True)):
            ref = ASSETS[first]

            def ddts(rate=ref.rate, flip=0, groups=2, modifiers=0x80):
                duration = (rate // 48000).bit_length() - 1
                flags = duration << 30 | ref.kind << 25 | 31 << 18
                return pack('>IIIBIHB', rate, 0, 0, 24, flags ^ flip, groups, modifiers)

            audio = Track(self.sequence(first), 512, ref.rate, ddts(), 48000, EDITS, fourcc=b'dtsh')
            data, positions = movie(pcm_track(), audio, movie_clock=48000, fragmented=fragmented, fragment_size=2)
            src = self.root / ('fragmented.mp4' if fragmented else 'multi.mp4')
            src.write_bytes(data)
            self.check_track(src, 1, positions[1], [(a, a + n) for a, n in EDITS])
            for field, wrong in [('construction', ddts(flip=1 << 25)), ('core size', ddts(flip=1 << 4)),
                                 ('core layout', ddts(flip=1 << 18)), ('first rate', ddts(rate=96000)),
                                 ('groups', ddts(groups=0xf)), ('multi-asset', ddts(modifiers=0))]:
                with self.subTest(first=first, field=field):
                    src.write_bytes(movie(replace(audio, udts=wrong), movie_clock=48000, fragmented=fragmented)[0])
                    row, = self.invoke('tracks', src)
                    self.assertFalse(row['codec_supported'], row)

    def test_presentations_sharing_one_asset(self):
        if not args.cli:
            self.skipTest('requires file CLI')
        # MultiAssetFlag follows physical assets, not the number of presentations.
        units = tuple(multiplex((parts[0],), order=(0,), masks=(1, 1), links=(0, 0)) for parts in self.assets)
        src = self.root / 'shared.mp4'
        for multiple in (False, True):
            ddts = pack('>IIIBIHB', 48000, 0, 0, 24, 19 << 25 | 31 << 18, 2, int(multiple) << 7)
            track = Track(units, 512, 48000, ddts, 48000, (), fourcc=b'dtsh')
            src.write_bytes(movie(track, movie_clock=48000)[0])
            row, = self.invoke('tracks', src)
            self.assertEqual(row['codec_supported'], not multiple, row)
            if not multiple:
                self.assertEqual([p['asset_index'] for p in row['dts_presentations']], [0, 0])
            for n in ('0', '1'):
                result = subprocess.run([args.cli, 'inspect', src, '--dts-native-core', '--presentation', n],
                                        capture_output=True)
                self.assertEqual(result.returncode, int(multiple), result.stderr)

    def test_external_core_hra_movie(self):
        if not args.cli:
            self.skipTest('requires file CLI')
        # Table E-2 construction 5. The separate Core belongs to asset 0.
        hra = self.root / 'xxch-5.dts'
        units = []
        for i, (base, xxch, _) in enumerate(layers(hd(hra).samples)):
            parts = (asset(base, kind=5, channels=8, extra=xxch), self.assets[i][0])
            units.append(base + multiplex(parts, order=(i % 2, 1 - i % 2), masks=(2, 1), links=(1, 0)))
        flags = 5 << 25 | 1 << 24 | 9 << 18 | len(base) << 4
        ddts = pack('>IIIBIHB', 48000, 0, 0, 24, flags, 0x84b, 0x80)
        track = Track(tuple(units), 512, 48000, ddts, 48000, (), fourcc=b'dtsh', waveforms=8)
        src = self.root / 'hra.mp4'
        src.write_bytes(movie(track, movie_clock=48000)[0])
        row, = self.invoke('tracks', src)
        self.assertTrue(row['codec_supported'], row)
        self.assertEqual([p['dts_profile_option'] for p in row['dts_presentations']],
                         ['--dts-native-core', '--dts-native-hra'])
        if self.caps['scene_adapt_bed']:
            self.assertEqual(self.render(src, '--dts-native-hra', '--presentation', '1'),
                             self.render(hra, '--dts-native-hra'))

    def test_delayed_objects(self):
        if not args.cli:
            self.skipTest('requires file CLI')
        # The second programme can be inspected after the first one has
        # advanced beyond one AU to acquire the XLL lossless boundary.
        d4 = Programme('d4-history', 'objects', 21, 8)
        parts = d4.encode(self.root, buffered=True)
        core = ASSETS[0].encode(self.root)
        units = tuple(multiplex((core[i % 3], part), order=(i % 2, 1 - i % 2), masks=(2, 1), links=(1, 0))
                      for i, part in enumerate(parts))
        src = self.root / 'delayed.mkv'
        src.write_bytes(matroska_tracks([mkv_entry(2)], [(1, 0, units, 0, 'ebml', 85)]))
        row, = self.invoke('tracks', src)
        objects, other = row['dts_presentations']
        self.assertEqual((objects['dts_profile_option'], objects['probe']), (d4.option, 'first_lossless_access_unit'))
        self.assertEqual(other['dts_profile_option'], '--dts-native-core')
        opts = ('--presentation', '0')
        frames = [f for f in self.invoke('inspect', src, d4.option, *opts) if f['type'] == 'frame']
        self.assertEqual([f['exss_asset'] for f in frames], [1] * len(units))
        self.assertEqual([f['au'] for f in frames if f['hd_core_residual']], [2])
        self.assertEqual(frames[2]['dts_active_ids'], list(range(5)))
        if self.caps['scene_adapt_bed']:
            expected = self.render(self.root / 'd4-pbr.dts', d4.option)
            self.assertTrue(self.render(src, d4.option, *opts) == expected)
            got = self.render(src, d4.option, *opts, '--dts-start-at-xll')
            self.assertTrue(got == expected[512 * 8:])


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('streams', type=Path)
    parser.add_argument('fixture', type=Path)
    parser.add_argument('--cli', type=Path)
    args, tests = parser.parse_known_args()
    unittest.main(argv=[__file__, *tests])
