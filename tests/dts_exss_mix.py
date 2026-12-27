# SPDX-License-Identifier: Apache-2.0
"""Sample-level checks for DTS-HD presentations that combine multiple active assets."""
import argparse
from binascii import crc_hqx
from itertools import permutations, product
from math import sqrt
from pathlib import Path
from struct import iter_unpack, pack
import subprocess
import tempfile
import unittest

import dts_xxch_reference_extensions as extensions
from cli_tests import get_bits, matroska_tracks, put_bits, wav_payload
from dts_express import content, tonal, wrap
from dts_express_container import mkv_entry, movie
from dts_exss_chain import substream
from dts_hd_mp4_cli import hd
from dts_mp4_cli import clip, rows
from dts_mp4_fixture import Track, pcm_track
from dts_standalone_xll_cli import standalone
from fixtures.dts_embedded import (RATE_FIELDS, alignment_parts, asset, bits, core_parts, joined_core, low_rate_core,
                                   multiplex, omit_static, split)
from fixtures.dts_mix import (Direct, Matrix, core_aux, core_range, delayed_mix, drc_mix,
                              matrix_programme, mix_au, stereo_mix, with_timecode, xll_parts)
from fixtures.mix_resample import resample


IDENTITY = ((61, 0), (0, 61))


def drc_gain(db, percent=100):
    """Apply the requested compression to dB before converting to amplitude."""
    return 10 ** (db * percent / 2000)


def frames(data, channels=2):
    return tuple(iter_unpack('<' + 'f' * channels, data))


def gain(db):
    """Nearest Q15 value at a known D.11 scale, with the equal-power row."""
    return round(32768 * (sqrt(0.5) if db == -3 else 10 ** (db / 20)))


def ramp(a, b, i):
    """C.7 linear interpolation between integer endpoints, rounded half up."""
    return ((512 - i) * a + i * b + 256) // 512


def lbr(unit, distance=1):
    # Table 7-7 coding mode 2. Each input has a 36-byte outer header.
    payload = unit[36:]
    sync = payload.startswith(bytes.fromhex('0a801921'))
    nav = bits((2, 0), (2, 2), (14, len(payload) - 1), (1, int(sync)))
    return nav + (bits((2, (1, 2, 4, 8).index(distance))) if sync else ''), payload


def direct_mix(cores, external=False, descriptor=False):
    alternate = cores[1:] + cores[:1]
    if not external:
        return stereo_mix(cores)
    if descriptor:
        # An explicit ID 0 descriptor refers to the same external Core
        # via the low bit of nuCoreExtensionMask.
        primary = (bits((2, 0), (2, 0), (12, 1)), bytes(4))
        return tuple(a + mix_au((primary, b), (None, Direct(61 if i == 0 else 0)), order=(i % 2, 1 - i % 2))
                     for i, (a, b) in enumerate(zip(cores, alternate)))
    # Asset 0 uses the preceding Core. Only ID 1 has an ExSS descriptor.
    return tuple(a + mix_au((a, b), (None, Direct(61 if i == 0 else 0)), order=(1,), masks=(3,))
                 for i, (a, b) in enumerate(zip(cores, alternate)))


class MixedAudio(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.root = Path(tmp.name)
        subprocess.run([args.fixture, cls.root], check=True)
        cls.cores = hd(cls.root / 'core-varying.dts').samples
        cls.alt = cls.cores[1:] + cls.cores[:1]
        cls.surround = tuple(split(au)[0] for au in hd(cls.root / 'fixed.dts').samples)

    def decode(self, units, *opts, mode='mix', reject=False):
        src, dst = self.root / 'mix.dts', self.root / 'mix.f32'
        src.write_bytes(b''.join(units))
        dst.unlink(missing_ok=True)
        proc = subprocess.run([args.streams, 'decode', 'dts-' + mode, src, dst, *opts],
                              text=True, capture_output=True)
        if reject:
            self.assertEqual(proc.returncode, 1, proc.stderr)
            self.assertFalse(dst.exists())
            return proc.stderr
        self.assertEqual(proc.returncode, 0, proc.stderr)
        report, = rows(proc.stdout)
        data = dst.read_bytes()
        dst.unlink()
        self.assertEqual(len(data), report['channels'] * report['frames'] * 4)
        return report, data

    def source(self, units):
        report, data = self.decode(units, mode='core')
        return frames(data, report['channels'])

    def compare(self, units, expected, *, index=0, mask=3, ticks=512, rate=48000, percent=None, preroll=0,
                lookahead=0, relative=None, last_primary=None):
        opts = ('--presentation', str(index))
        if percent is not None:
            opts += ('--mix-drc', str(percent))
        warmup = ('--preroll', str(preroll)) if preroll else ()
        report, data = self.decode(units, *opts, *warmup)
        self.assertEqual(report['backend_profile'], 'native_exss_mix')
        # Voices on one clock keep the immediate, unconverted mix.
        self.assertEqual(report.get('exss_resampled', False), bool(lookahead))
        self.assertEqual(report.get('exss_mix_lookahead_samples', 0), lookahead)
        if last_primary is None:
            last_primary = (mask & -mask).bit_length() - 1
        self.assertEqual((report['presentation'], report['asset_index'], report['asset_mask']),
                         (index, last_primary, mask))
        self.assertEqual((report['sample_rate'], report['frames'], report['channels']),
                         (rate, ticks * (len(units) - preroll), len(expected[0])))
        self.assertEqual(report['access_units'], len(units) - preroll)
        decoded = frames(data, report['channels'])
        self.assertEqual(len(decoded), len(expected))
        # A relative bound scales with the programme peak, for quiet fixtures.
        delta = 2e-7 if relative is None else relative * max(abs(v) for f in expected for v in f)
        for i, (actual, reference) in enumerate(zip(decoded, expected)):
            for ch, (value, want) in enumerate(zip(actual, reference)):
                self.assertAlmostEqual(value, want, delta=delta, msg=f'frame {i}, channel {ch}')
        if len(units) > preroll + 1:
            _, primed = self.decode(units, *opts, '--preroll', str(preroll + 1))
            self.assertEqual(primed, data[ticks * report['channels'] * 4:])
        return report

    def test_direct(self):
        # Secondary flag true scales the main audio. Both arms keep filter
        # history when the two assets swap physical order after each AU.
        a, b = self.source(self.cores), self.source(self.alt)
        expected = [tuple(x * max(0, min(1, 2 - i / 512)) + y for x, y in zip(u, v))
                    for i, (u, v) in enumerate(zip(a, b))]
        for external in (False, True):
            with self.subTest(external=external):
                units = direct_mix(self.cores, external)
                self.compare(units, expected)
                if external:
                    self.decode([units[0][len(self.cores[0]):]], '--presentation', '0', reject=True)
                    # Asset 1 changes the Core gain even though the later
                    # descriptors omit their mapping and mixing layout.
                    continued = [units[0]] + [a + omit_static(u[len(a):])
                                              for a, u in zip(self.cores[1:], units[1:])]
                    self.compare(continued, expected)
        # Secondary flag false applies the same control to the contributor.
        units = [mix_au((x, y), (None, Direct((49, 0), secondary=False)))
                 for x, y in zip(self.cores, self.alt)]
        self.compare(units, [(u[0] + v[0] * gain(-6) / 32768, u[1]) for u, v in zip(a, b)])

    def test_direct_speaker_order(self):
        # Per-output scales in the stream are FC, FL, FR, Ls, Rs, LFE.
        # The first configuration is stereo. The primary asset is 5.1.
        control = Direct((0, 0, 61, 55, 49, 31, 16, 11))
        units = [mix_au((x, y), (None, control), channels=(6, 2), layouts=(2, 15))
                 for x, y in zip(self.surround, self.cores)]
        main, extra = self.source(self.surround), self.source(self.cores)
        scales = [gain(db) / 32768 for db in (-3, -6, 0, -40, -15, -30)]
        expected = [tuple(x * g + y for x, g, y in zip(u, scales, v + (0, 0, 0, 0)))
                    for u, v in zip(main, extra)]
        report = self.compare(units, expected)
        self.assertEqual(report['speakers'], ['FL', 'FR', 'FC', 'LFE', 'Ls', 'Rs'])

    def test_primary_direct(self):
        main, extra = self.source(self.cores), self.source(self.alt)
        controls = (Direct((49, 0), secondary=False), Direct(61))
        units = [mix_au((x, y), controls) for x, y in zip(self.cores, self.alt)]
        self.compare(units, [(a[0] * gain(-6) / 32768 + b[0], b[1]) for a, b in zip(main, extra)])

        # A late first control starts at the previous, unscaled main gain.
        controls = (None, Direct(0, secondary=False), None)
        units = [mix_au((x, y), (c, Direct(61))) for x, y, c in zip(self.cores, self.alt, controls)]
        expected = []
        for i, (a, b) in enumerate(zip(main, extra)):
            g = ramp(32768, 0, max(0, min(512, i - 512))) / 32768
            expected.append(tuple(x * g + y for x, y in zip(a, b)))
        self.compare(units, expected)

    def test_separate_core_declarations(self):
        a, b, _ = self.cores
        descriptor = (bits((4, 0), (12, 1)), b'\x00')
        for ch, hz in [(1, 48000), (6, 48000), (2, 96000)]:
            with self.subTest(channels=ch, rate=hz):
                unit = a + mix_au((descriptor, b), (None, Direct(61)), channels=(ch, 2), rates=(hz, 48000))
                self.decode([unit], '--presentation', '0', reject=True)
                self.decode([unit], '--presentation', '1', mode='core', reject=True)

    def test_unmapped_stereo(self):
        # A type 000 supplementary signal has no standalone speaker
        # placement. Its matrix swaps the two coded channels.
        controls = (None, Matrix(0, ((0, 61), (49, 0))))
        units = [mix_au((x, y), controls, unmapped=(1,)) for x, y in zip(self.cores, self.alt)]
        self.compare(units, [(r * gain(-6) / 32768, l) for l, r in self.source(self.alt)])
        self.decode(units, '--presentation', '2', mode='core', reject=True)

    def test_unmapped_sum_difference(self):
        # The matrix operates on restored L/R. Swap the signals at unity
        # and mute the main asset so both routes can be checked exactly.
        paired = (self.root / 'core-ms.dts').read_bytes()
        direct = (self.root / 'core-lr.dts').read_bytes()
        both = bytearray(paired)
        both[12] |= 0x20  # AMODE 3 with SUMF still requires a single butterfly.
        sumf = bytearray(both)
        sumf[8] &= ~0x40  # AMODE 2 with SUMF
        split_pair = core_parts(joined_core((both, both)), 2, cuts=(4,), mix=True)
        a, b, _ = self.cores
        parts = (paired, a, *split_pair, sumf, b)
        control = Matrix(0, ((0, 61), (61, 0)))
        units = [mix_au((main, part), (None, control if i == 0 else None), unmapped=(1,),
                        order=(i % 2, 1 - i % 2))
                 for i, (main, part) in enumerate(zip(self.cores * 2, parts))]
        expected = [(r, l) for l, r in self.source((direct, a, direct, direct, direct, b))]
        self.assertTrue(any(l * r < 0 for l, r in expected[:512]))
        self.compare(units, expected, relative=0)
        # The next Core sync alone cannot supply the missing initial matrix.
        self.decode(units[2:], '--presentation', '0', reject=True)
        self.decode(units, '--presentation', '2', mode='native-auto', reject=True)

    def test_unmapped_core_boundaries(self):
        # Keep each ExSS input count consistent with its payload, except
        # for the final case where a stereo pair claims one matrix row.
        for name, count in (('dual', 2), ('ltrt', 2), ('ms-lfe', 3), ('ms', 1)):
            with self.subTest(name=name):
                extra = hd(self.root / f'core-{name}.dts').samples[0]
                matrix = Matrix(0, ((61, 0),) * count)
                unit = mix_au((self.cores[0], extra), (None, matrix), channels=(2, count), unmapped=(1,))
                self.decode([unit], '--presentation', '0', reject=True)

    @staticmethod
    def matrix_samples(count, pair_bits=24, channels=(0, 1, 2)):
        # Same signed ramps as dts_fixture::sample, in XLL set order.
        scale = [(ch + 1, 2**(1 - pair_bits) if ch < 2 else 2**-23) for ch in channels]
        return [tuple((1301 * ch + i) * (-1 if i % 2 else 1) * s for ch, s in scale)
                for i in range(count)]

    def test_xll_matrix_input(self):
        # Two sets, three signals. Send channel 2 to FL, channel 1 to
        # FR and channel 3 to FL at -6 dB. Mute the primary completely.
        matrix = Matrix(0, ((0, 61), (61, 0), (49, 0)))
        for clock, rate in ((32000, 8000), (44100, 22050), (48000, 48000)):
            with self.subTest(clock=clock):
                primary = bytearray(self.cores[0])
                primary[8] = (primary[8] & 0xc3) | {32000: 3, 44100: 8, 48000: 13}[clock] << 2
                payload = (self.root / f'matrix-{rate}.xll').read_bytes()
                extra = asset(b'', kind=17, static=False, extra=payload)
                unit = mix_au((primary, extra), (None, matrix), channels=(2, 3), unmapped=(1,),
                              clock=clock, rates=(clock, rate))
                signals = self.matrix_samples(512 * rate // clock)
                if rate != clock:
                    signals = resample(signals, rate, clock)
                expected = [(b + c * gain(-6) / 32768, a) for a, b, c in signals]
                lead = (72 if clock == 44100 else 40) * (clock // rate) if rate != clock else 0
                self.check_xll(self.compare([unit], expected, rate=clock, lookahead=lead, relative=1e-6), 2)
                self.decode([unit], '--presentation', '2', mode='native-auto', reject=True)
                self.decode([unit], '--presentation', '2', mode='xll', reject=True)

    def test_xll_matrix_bands(self):
        # Route each reconstructed input at unity. The pair uses 16-bit
        # storage, the mono set 24-bit. Split the final upper-band segment
        # across AUs and reverse the asset order at the recovery point.
        samples = self.matrix_samples(2048, pair_bits=16)
        for rate, channels in ((128000, 3), (176400, 3), (192000, 3), (192000, 2)):
            ma = hd(self.root / f'ma-{rate}.dts').samples
            primary = asset(b'', kind=17, static=False, extra=split(ma[0])[1])
            name = 'matrix-pair' if channels == 2 else 'matrix'
            payload = (self.root / f'{name}-{rate}.xll').read_bytes()

            def unit(data, control=None, **buffer):
                extra = asset(b'', kind=17, static=False, extra=data, **buffer)
                return mix_au((primary, extra), (None, control), channels=(2, channels), unmapped=(1,),
                              order=(1, 0) if control else (0, 1), clock=rate // 4, rates=(rate, rate))

            routes = ((0, 1),) if channels == 2 else ((0, 1), (2, 0))
            for inputs in routes:
                with self.subTest(rate=rate, channels=channels, signals=inputs):
                    rows = tuple(tuple(61 if ch == src else 0 for src in inputs) for ch in range(channels))
                    units = [unit(payload[:-64], Matrix(0, rows), delay=1),
                             unit(payload[-64:], offset=None), unit(payload)]
                    active = [tuple(row[ch] for ch in inputs) for row in samples]
                    expected = [(0., 0.)] * 2048 + active * 2
                    report = self.compare(units, expected, rate=rate, ticks=2048, relative=0)
                    self.check_xll(report, 3, muted=2)
                    if args.cli:
                        src = self.root / 'matrix.dts'
                        src.write_bytes(b''.join(units))
                        pcm = b''.join(pack('<ff', *pair) for pair in expected)
                        self.check_xll_ranges(src, ('--dts-native-mix', '--presentation', '0'), pcm, 2048)
            damaged = bytearray(payload)
            damaged[-8] ^= 1  # Damage the last upper-band block, retaining the NAVI.
            matrix = Matrix(0, IDENTITY + ((0, 0),) * (channels - 2))
            self.decode([unit(damaged, matrix)], '--presentation', '0', reject=True)

    def test_xll_matrix_word_precision(self):
        # Both sets use five-bit allocation fields. Keep the two bands,
        # filter history and linear codes intact. Only the source scales
        # and storage words in the protected set headers change.
        data = bytearray((self.root / 'matrix-192000.xll').read_bytes())
        start = get_bits(data, 36, 8) + 1
        for precision, storage in ((16, 19), (20, 21)):
            end = start + get_bits(data, start * 8, 10) + 1
            channels = get_bits(data, start * 8 + 10, 4) + 1
            at = start * 8 + 14 + channels
            put_bits(data, at, 5, precision - 1)
            put_bits(data, at + 5, 5, storage - 1)
            data[end - 2:end] = pack('>H', crc_hqx(data[start:end - 2], 0xffff))
            start = end

        base = split(hd(self.root / 'ma-192000.dts').samples[0])[1]
        parts = tuple(asset(b'', kind=17, static=False, extra=x) for x in (base, data))
        route = Matrix(0, ((61, 0), (0, 0), (0, 61)))

        def unit(ceiling):
            return mix_au(parts, (None, route), channels=(2, 3), unmapped=(1,),
                          rates=(192000, 192000), pcm_bits=(24, ceiling))

        # The stereo source still uses 16 bits. The mono source moves
        # from 24 to 20 effective bits, a factor of 16 in amplitude.
        expected = [(left, mono * 16) for left, _, mono in self.matrix_samples(2048, pair_bits=16)]
        self.compare([unit(20)], expected, rate=192000, ticks=2048, relative=0)
        self.decode([unit(19)], '--presentation', '0', reject=True)

    def test_xll_matrix_recovery(self):
        ma = hd(self.root / 'ma-stereo.dts').samples
        compatible = self.source(tuple(split(au)[0] for au in ma * 2))
        full = frames(self.decode(ma * 2, mode='xll-core')[1])
        for rate in (12000, 24000, 48000, 96000, 192000):
            with self.subTest(rate=rate):
                units = matrix_programme(ma, (self.root / f'matrix-{rate}.xll').read_bytes(), rate)
                count = 512 * rate // 48000
                active = self.matrix_samples(count, pair_bits=16 if rate == 192000 else 24)
                mute = [(0., 0., 0.)] * (2 * count)
                fade = [tuple(x * i / (count - 1) for x in row) for i, row in enumerate(active)]
                signals = mute + active * 2 + mute + fade + active
                if rate != 48000:
                    signals = resample(signals, rate, 48000)
                expected = []
                for i, (a, b, c) in enumerate(signals):
                    au, t = divmod(i, 512)
                    left, right = (compatible if au % 4 == 0 else full)[i]
                    # A muted asset stays silent even inside the FIR lead.
                    # On recovery, interpolate its matrix on the main clock.
                    if au % 4 >= 2:
                        u = t / 512 if au % 4 == 2 else 1
                        left += b * (1 - u) + a * u
                        right += a * (1 - u) + (b + c) * u
                    expected.append((left, right))
                lead = 40 * max(1, 48000 // rate) if rate != 48000 else 0
                report = self.compare(units, expected, lookahead=lead, relative=1e-6)
                self.check_xll(report, 3, core=1, muted=2, faded=2, counts=(2, 0, 0))
                self.decode(units[:2], '--presentation', '0', reject=True)

    def test_xll_matrix_versions(self):
        # The main stereo bed waits one AU, the matrix input waits two.
        # AUs 2 and 3 carry the complete next version while playing the
        # preceding one. The matrix changes on the playback clock at AU 3.
        stereo = (self.root / 'xll-stereo.dts').read_bytes()
        main = xll_parts([stereo] * 6, kind=17)
        mono = ((61, 61), (0, 49), (49, 0))
        controls = (Matrix(61, IDENTITY + mono), None, None,
                    Matrix(61, IDENTITY[::-1] + mono), None, None)
        for rate in (48000, 192000):
            with self.subTest(rate=rate):
                a, b, c, d = [(self.root / f'matrix-{rate}-{v}.xll').read_bytes() for v in (0, 3, 5, 6)]
                chunks = ((a[:4], 2, 0), (a[4:], 0, None), (b, 1, 0), (c, 1, 0),
                          (d[:4], 1, 0), (d[4:], 0, None))
                units = []
                for i, (data, delay, offset) in enumerate(chunks):
                    extra = asset(b'', kind=17, static=False, extra=data, delay=delay, offset=offset)
                    units.append(mix_au((main[i], extra), (None, controls[i]), channels=(2, 5), unmapped=(1,),
                                        rates=(48000, rate), order=(i % 2, 1 - i % 2)))

                # Signed ramps in the active sets' original channel order.
                # The pair and two mono groups switch independently.
                samples = 512 * rate // 48000
                active = ((0, 1, 8, 4, 6), (2, 3, 8, 5, 6), (2, 3, 8, 4, 7), (0, 1, 8, 5, 7))
                signals = [row for group in active for row in self.matrix_samples(samples, channels=group)]
                if rate != 48000:
                    signals = resample(signals, rate, 48000)
                primary = self.matrix_samples(512, channels=(0, 1))
                pcm = bytearray(512 * 8)
                for row in primary:
                    pcm.extend(pack('<2f', *row))
                quiet = gain(-6) / 32768
                for n, (x, y, both, right, left) in enumerate(signals):
                    mix = max(0, min(1, (n - 512) / 512))
                    l, r = primary[n % 512]
                    l += x * (1 - mix) + y * mix + both + quiet * left
                    r += y * (1 - mix) + x * mix + both + quiet * right
                    pcm.extend(pack('<2f', l, r))
                report = self.compare(units, frames(pcm), lookahead=0 if rate == 48000 else 40,
                                      relative=0 if rate == 48000 else 1e-6)
                self.check_xll(report, 3, muted=3, counts=(0, 1, 0))
                if args.cli and rate == 48000:
                    src = self.root / 'versions.dts'
                    src.write_bytes(b''.join(units))
                    self.check_xll_ranges(src, ('--dts-native-mix', '--presentation', '0'), pcm, 3 * 512)

    def test_xll_matrix_inactive_segments(self):
        # A damaged final upper-band segment belongs to channel 7.
        # Its bytes always occupy a NAVI entry, even when 6 is selected.
        primary = split(hd(self.root / 'ma-192000.dts').samples[0])[1]
        main = asset(b'', kind=17, static=False, extra=primary)
        lower = mix_au((main,), (None,), masks=(1,), rates=(192000,))
        matrix = Matrix(0, ((0, 0),) * 3 + IDENTITY)

        def unit(payload):
            extra = asset(b'', kind=17, static=False, extra=payload)
            return lower + substream((extra,), (matrix,), (1, 1), channels=(5,), unmapped=(0,), rates=(192000,))

        first, second = [bytearray((self.root / f'matrix-192000-{v}.xll').read_bytes()) for v in (0, 6)]
        first[-8] ^= 1
        for payload, inputs in ((first, (4, 6)), (second, (5, 7))):
            self.compare([unit(payload)], self.matrix_samples(2048, channels=inputs),
                         mask=0x101, ticks=2048, rate=192000, relative=0)
        second[-8] ^= 1
        self.decode([unit(second)], '--presentation', '0', reject=True)
        # Damage the inactive set's header CRC after the 14-byte common
        # header and two 12-byte set headers, including their checksums.
        first[14 + 2 * 12 - 1] ^= 1
        self.decode([unit(first)], '--presentation', '0', reject=True)

    def test_xll_matrix_version_rows(self):
        def unit(name, channels=2, control=None):
            payload = (self.root / f'matrix-{name}.xll').read_bytes()
            extra = asset(b'', kind=17, static=False, extra=payload)
            return mix_au((self.cores[0], extra), (None, control), channels=(2, channels), unmapped=(1,))

        # The active version moves across a fixed mono set. With the same
        # inherited matrix the fixed signal moves from the right to the left.
        stereo = Matrix(0, IDENTITY)
        wide = unit('width', 2, stereo)
        units = [wide, unit('before'), unit('interleaved')]
        expected = [row for pair in ((0, 1), (0, 1), (1, 2)) for row in self.matrix_samples(512, channels=pair)]
        self.compare(units, expected, relative=0)

        # The same group also has a one-channel selection. It needs one
        # matrix row, and changing the total during playback requires reset.
        mono = Matrix(0, ((61, 0),))
        narrow = unit('narrow', 1, mono)
        self.compare([narrow], [(x, 0.) for (x,) in self.matrix_samples(512, channels=(2,))], relative=0)
        for bad in ([unit('missing', 2, stereo)], [unit('conflict', 2, stereo)], [unit('width', 1, mono)],
                    [unit('narrow', 2, stereo)], [wide, narrow]):
            self.decode(bad, '--presentation', '0', reject=True)

    def test_xll_matrix_width_changes(self):
        # Three rows receive 2+1, then 1+2, then the same active versions
        # in reversed set order. Group numbers stay fixed at 3 and 1.
        source = {48000: (self.root / 'xll-stereo.dts').read_bytes(),
                  192000: hd(self.root / 'ma-192000.dts').samples[0]}
        controls = (Matrix(0, IDENTITY + ((61, 61),)), None, None, Matrix(0, IDENTITY[::-1] + ((61, 61),)))
        for rate, out in product(source, repeat=2):
            with self.subTest(input_rate=rate, output_rate=out):
                main = asset(b'', kind=17, static=False, extra=split(source[out])[1])
                a, b, c = [(self.root / f'matrix-{name}-{rate}.xll').read_bytes()
                           for name in ('two-one', 'one-two', 'crossed')]
                # The XLL selection is due one AU after its sync. The last
                # permutation coincides with a new cross-feed matrix.
                units = []
                for i, payload in enumerate((a, b, c[:4], c[4:])):
                    extra = asset(b'', kind=17, static=False, extra=payload, delay=1, offset=None if i == 3 else 0)
                    units.append(mix_au((main, extra), (None, controls[i]), channels=(2, 3), unmapped=(1,),
                                        rates=(out, rate), order=(i % 2, 1 - i % 2)))
                samples, ticks = 512 * rate // 48000, 512 * out // 48000
                active = ((0, 1, 5), (2, 3, 4), (3, 4, 2))
                rows = [row for group in active for row in self.matrix_samples(samples, channels=group)]
                if rate != out:
                    rows = resample(rows, rate, out)
                pcm = bytearray(ticks * 8)
                for n, (x, y, z) in enumerate(rows):
                    fraction = max(0, n - 2 * ticks) / ticks
                    pcm.extend(pack('<2f', x + (y - x) * fraction + z, y + (x - y) * fraction + z))
                lead = 0 if rate == out else 40 * max(1, out // rate)
                report = self.compare(units, frames(pcm), rate=out, ticks=ticks, lookahead=lead,
                                      relative=0 if rate == out else 1e-6)
                self.check_xll(report, 3, muted=2)

    def test_xll_matrix_stream_switch(self):
        # A pending three-row header is discarded at the first switch.
        # The next stream splits its first five-row frame across two AUs.
        # Only the transition carries the new matrix, including on return.
        cores = (self.cores * 3)[:8]
        reference = self.source(cores)
        narrow = Matrix(61, IDENTITY + ((0, 0),))
        wide = Matrix(0, ((0, 61), (0, 0), (61, 0), (61, 0), (0, 61)), post=36)
        back = Matrix(61, narrow.rows, post=18)
        # C.5. D.11 rows 36 and 18 give -42 and -51 dB before the
        # fixed +45 dB multiplier. The initial post gain is unity.
        wide_post, back_post = [(gain(db) * 5827066 + 512) // 1024 for db in (-42, -51)]
        for rate in (48000, 192000):
            count = 512 * rate // 48000
            a, b, c = [(self.root / f'matrix-{rate}{suffix}.xll').read_bytes() for suffix in ('', '-0', '-6')]
            parts = ((a + a[:4], 0, 0, narrow), (a[-4:] + b[:4], 1, 4, wide), (b[4:], 1, None, None),
                     (c, 1, 0, None), (a, 3, 0, back)) + ((a, 3, 0, None),) * 3

            def unit(i, primary, control):
                data, stream, offset, _ = parts[i]
                extra = asset(b'', kind=17, static=False, extra=data, stream_id=stream, delay=int(i == 1), offset=offset)
                return mix_au((primary, extra), (None, control), channels=(2, 5 if stream == 1 else 3),
                              unmapped=(1,), rates=(48000, rate), order=(i % 2, 1 - i % 2))

            def play(rows, fade=False):
                if fade:
                    for i in range(count):
                        rows[i] = tuple(x * i / (count - 1) for x in rows[i])
                return rows if rate == 48000 else resample(rows, rate, 48000)

            pair = self.matrix_samples(count, 16 if rate == 192000 else 24, (0, 1))
            routed = [(x + y, z + w) for channels in ((8, 4, 0, 6), (8, 5, 0, 7))
                      for x, y, z, w in self.matrix_samples(count, channels=channels)]
            mute = [(0., 0.)] * 512
            signals = play(pair) + mute + play(routed, True) + mute + play(pair * 3, True)
            expected = []
            for i, ((l, r), (x, y)) in enumerate(zip(reference, signals)):
                # The main scale and post gain ramp on the output clock
                # through both muted intervals. Post applies to both arms.
                first = max(0, min(512, i - 512))
                second = max(0, min(512, i - 2048))
                scale = (512 - first + second) / 512
                post = ramp(wide_post, back_post, second) if second else ramp(1 << 20, wide_post, first)
                expected.append(((l * scale + x) * post / 2**20, (r * scale + y) * post / 2**20))

            # The grouped Core queues both widths before the first read.
            for main in (cores, alignment_parts(cores, 4, kind=19, mix=True)):
                units = [unit(i, primary, parts[i][3]) for i, primary in enumerate(main)]
                report = self.compare(units, expected, lookahead=40 if rate == 192000 else 0, relative=1e-6)
                self.check_xll(report, 2, muted=2, faded=2)
            # An old matrix cannot be inherited across a change of width.
            self.decode([unit(0, cores[0], narrow), unit(1, cores[1], None)], '--presentation', '0', reject=True)

    def test_xll_matrix_full_width(self):
        # Four 16-channel sets. Each row has a unique pair of sends
        # and an impulse at a distinct time, including across set boundaries.
        data = (self.root / 'matrix-64-12000.xll').read_bytes()
        extra = asset(b'', kind=17, static=False, extra=data)

        def unit(count):
            rows = tuple((61 - 2 * (i // 8), 61 - 2 * (i % 8)) for i in range(count))
            return mix_au((self.cores[0], extra), (None, Matrix(0, rows)), channels=(2, count),
                          unmapped=(1,), rates=(48000, 12000))

        # Constant gains commute with conversion. Sum the tagged integer
        # ramps at 12 kHz using every pair of 0 through -7 dB gains.
        columns = tuple(zip(*product([gain(-i) / 32768 for i in range(8)], repeat=2)))
        stereo = []
        for t, row in enumerate(self.matrix_samples(128, channels=range(64))):
            tagged = [x + (0.25 if t == 2 * ch else 0) for ch, x in enumerate(row)]
            stereo.append(tuple(sum(x * g for x, g in zip(tagged, weights)) for weights in columns))
        self.compare([unit(64)], resample(stereo, 12000, 48000), lookahead=160, relative=1e-6)
        for count in (63, 65):
            self.decode([unit(count)], '--presentation', '0', reject=True)

    def test_xll_matrix_boundaries(self):
        frame = (self.root / 'matrix-48000.xll').read_bytes()
        matrix = Matrix(0, ((0, 61), (61, 0), (49, 0)))

        def unit(payload, control, n=3):
            extra = asset(b'', kind=17, static=False, extra=payload)
            return mix_au((self.cores[0], extra), (None, control), channels=(2, n), unmapped=(1,))

        good = unit(frame, matrix)
        pair = (self.root / 'matrix-pair.xll').read_bytes()
        self.compare([unit(pair, Matrix(0, IDENTITY), 2)], [x[:2] for x in self.matrix_samples(512)])
        # A one-to-one XLL set carries an incompatible internal map.
        mapped = split((self.root / 'xll-stereo.dts').read_bytes())[1]
        for bad in ([unit(frame, None)], [unit(frame, Matrix(0, IDENTITY), 2)],
                    [unit(frame, Matrix(0, IDENTITY * 2), 4)], [unit(mapped, Matrix(0, IDENTITY), 2)],
                    [good, unit(pair, None, 2)], [unit(frame[:-4], matrix)]):
            self.decode(bad, '--presentation', '0', reject=True)

    def test_matrix_update_and_inheritance(self):
        # A full gain row, asymmetric cross-feed, then a different sparse
        # map. AU 2 inherits the new map without another explicit update.
        controls = (Matrix((61, 49), ((61, 43), (0, 55))),
                    Matrix((16, 0), ((0, 49), (61, 0)), post=36), None)
        units = [mix_au((x, y), (None, c), order=(i % 2, 1 - i % 2))
                 for i, (x, y, c) in enumerate(zip(self.cores, self.alt, controls))]
        # C.5 uses D.11 row 36 (-42 dB), multiplied by the Q15 +45 dB gain.
        post = (gain(-42) * 5827066 + 512) // 1024
        expected = []
        for i, ((left, right), (l2, r2)) in enumerate(zip(self.source(self.cores), self.source(self.alt))):
            t = max(0, min(512, i - 512))
            g = ramp(1 << 20, post, t) / (1 << 35)
            expected.append(((left * ramp(32768, gain(-30), t) + l2 * ramp(32768, 0, t) +
                              r2 * ramp(0, 32768, t)) * g,
                             (right * ramp(gain(-6), 0, t) + l2 * ramp(gain(-9), gain(-6), t) +
                              r2 * ramp(gain(-3), 0, t)) * g))
        self.compare(units, expected)
        self.decode(units[2:], '--presentation', '0', reject=True)

    def test_matrix_surround(self):
        # Input L feeds R and LFE. Input R feeds C and Ls. Other main
        # channels pass through. Table 7-10 assigns C to the first bit.
        control = Matrix((0, 61, 61, 0, 61, 0), ((0, 0, 49, 0, 0, 55), (61, 0, 0, 16, 0, 0)))
        units = [mix_au((x, y), (None, control), channels=(6, 2), layouts=(15,))
                 for x, y in zip(self.surround, self.cores)]
        main, extra = self.source(self.surround), self.source(self.cores)
        expected = [(a[0], a[1] + l * gain(-6) / 32768, r, l * gain(-3) / 32768,
                     r * gain(-30) / 32768, a[5])
                    for a, (l, r) in zip(main, extra)]
        self.compare(units, expected)
        # Reverse the roles: the six rows now name the six input speakers.
        control = Matrix(0, ((61, 0), (0, 49), (0, 0), (0, 0), (16, 0), (0, 61)))
        units = [mix_au((x, y), (None, control), channels=(2, 6))
                 for x, y in zip(self.cores, self.surround)]
        self.compare(units, [(a[2] + a[5] * gain(-30) / 32768, a[0] * gain(-6) / 32768 + a[3])
                             for a in main])

    def test_stage_order_and_post_gain(self):
        # The third asset scales the whole preceding sum. Only the highest
        # active ID contributes post gain, regardless of descriptor order.
        third = self.cores[-1:] + self.cores[:-1]
        stages = (None, Matrix(49, ((61, 0), (0, 61)), post=18), Matrix(55, ((0, 61), (61, 0))))
        units = [mix_au(inputs, stages, masks=(1, 7), order=(2, 1, 0))
                 for inputs in zip(self.cores, self.alt, third)]
        expected = [tuple((x * gain(-6) / 32768 + y) * gain(-3) / 32768 + z
                          for x, y, z in zip(a, b, reversed(c)))
                    for a, b, c in zip(self.source(self.cores), self.source(self.alt), self.source(third))]
        self.compare(units, expected, index=1, mask=7)

    def check_drc(self, record, assets, *, rev2=0, custom=0, percent=100):
        settings = record['exss_drc']
        self.assertEqual((settings['requested_percent'], settings['asset_mask'],
                          settings['rev2_mask'], settings['custom_mask']),
                         (percent, assets, rev2, custom))

    def test_drc_modes(self):
        # Table 7-12. A custom code acts on both inputs, independent of
        # either full-mix code. The other modes select just the named sides.
        left, right = self.source(self.cores), self.source(self.alt)
        for mode, (ma, mb, mask) in enumerate([(-6, 0, 1), (0, 3, 2), (-6, 3, 3), (-9, -9, 0)]):
            with self.subTest(mode=mode):
                matrix = Matrix(61, IDENTITY, mode=mode, limit=7, custom=91)
                units = [mix_au((a, b), (None, matrix), drc=(103, 139))
                         for a, b in zip(self.cores, self.alt)]
                expected = [tuple(x * drc_gain(ma, 41) + y * drc_gain(mb, 41) for x, y in zip(u, v))
                            for u, v in zip(left, right)]
                report = self.compare(units, expected, percent=41)
                self.check_drc(report, mask, percent=41, custom=2 if mode == 3 else 0)

        # Code 0 and 255 are finite gains, including on a replacement
        # where the previous mixture is completely attenuated.
        for code, db in [(0, -31.75), (255, 32)]:
            matrix = Matrix(0, IDENTITY, mode=1, limit=7)
            units = [mix_au((a, b), (None, matrix), drc=(None, code))
                     for a, b in zip(self.cores, self.alt)]
            # Round the +32 dB result to output precision before comparison.
            expected = frames(b''.join(pack('<ff', x * drc_gain(db), y * drc_gain(db)) for x, y in right))
            self.compare(units, expected)

    def test_drc_limits(self):
        # Table 7-13, including the final 90 -> 100 step. Missing DRC
        # coefficients leave the corresponding audio at its original gain.
        a, b = self.cores[:2]
        reference = list(zip(self.source([a]), self.source([b])))
        for limit, amount in enumerate((0, 15, 30, 45, 60, 75, 90, 100)):
            with self.subTest(limit=limit):
                matrix = Matrix(61, IDENTITY, limit=limit)
                unit = mix_au((a, b), (None, matrix), drc=(103, None))
                expected = [tuple(x * drc_gain(-6, amount) + y for x, y in zip(u, v)) for u, v in reference]
                self.check_drc(self.compare([unit], expected), 1 if amount else 0)
        missing = mix_au((a, b), (None, Matrix(61, IDENTITY, limit=1)))
        plain = [tuple(x + y for x, y in zip(u, v)) for u, v in reference]
        self.check_drc(self.compare([missing], plain), 0)
        # Direct mixing omits both mixer DRC fields. Their defaults are
        # mode 2 (both inputs) and limit 7 (full requested amount).
        direct = mix_au((a, b), (None, Direct(61)), drc=(103, 139))
        expected = [tuple(x * drc_gain(-6) + y * drc_gain(3) for x, y in zip(u, v))
                    for u, v in reference]
        self.check_drc(self.compare([direct], expected), 3)
        for percent in (0, 37, 85):
            with self.subTest(percent=percent):
                amount = min(percent, 60)
                expected = [tuple(x * drc_gain(-6, amount) + y * drc_gain(3, amount)
                                  for x, y in zip(u, v)) for u, v in reference]
                report = self.compare(drc_mix(self.cores)[:1], expected, percent=percent)
                self.check_drc(report, 3 if percent else 0, percent=percent)

    def test_drc_updates(self):
        # AU 1 retains the routes but resets the omitted DRC fields to
        # mode 2 and limit 7 (§7.5.3.3). AU 2 selects current-only DRC.
        controls = (Matrix(61, IDENTITY, limit=4, mode=0), None, Matrix(61, IDENTITY, limit=7, mode=1))
        codes = ((103, 139), (143, 95), (151, 103))
        units = [mix_au((a, b), (None, controls[i]), order=(i % 2, 1 - i % 2), drc=codes[i])
                 for i, (a, b) in enumerate(zip(self.cores, self.alt))]
        expected = []
        for i, (u, v) in enumerate(zip(self.source(self.cores), self.source(self.alt))):
            ma, mb = [(-3.6, 0), (4, -8), (0, -6)][i // 512]
            expected.append(tuple(x * drc_gain(ma) + y * drc_gain(mb) for x, y in zip(u, v)))
        self.check_drc(self.compare(units, expected), 3)
        if args.cli:
            src = self.root / 'dynamic.dts'
            src.write_bytes(b''.join(units))
            audit = rows(subprocess.check_output([args.cli, 'inspect', src, '--dts-native-mix',
                                                  '--presentation', '0'], text=True))
            masks = [f['exss_drc']['asset_mask'] for f in audit if f['type'] == 'frame']
            self.assertEqual(masks, [1, 3, 2])

    def test_drc_rev2(self):
        # Table 7-7. The primary has Rev2 coefficients on both halves.
        # The unsupported revision on the other asset suppresses older codes.
        matrix = Matrix(61, IDENTITY, limit=7)
        units = [mix_au((a, b), (None, matrix), drc=(135, 95),
                        rev2=((103, 151), (99, 85)), versions=(1, 2))
                 for a, b in zip(self.cores, self.alt)]
        expected = [tuple(x * drc_gain((-6, 6)[i // 256 % 2]) + y for x, y in zip(u, v))
                    for i, (u, v) in enumerate(zip(self.source(self.cores), self.source(self.alt)))]
        self.check_drc(self.compare(units, expected), 1, rev2=1)
        src = self.root / 'revision.dts'
        src.write_bytes(units[0])
        row, = rows(subprocess.check_output([args.streams, 'inspect', 'dts', src], text=True))
        self.assertEqual([(a['drc_revision'], a['drc_codes']) for a in row['assets']],
                         [(1, [103, 151]), (2, [])])
        # Only one coefficient supplied where the header requires two.
        # The next asset descriptor must stay outside the read boundary.
        truncated = mix_au(self.cores[:2], (None, matrix), rev2=((103,), None))
        self.decode([truncated], '--presentation', '0', reject=True)
        invalid = mix_au(self.cores[:2], (None, matrix), rev2=((103, 151), None), versions=(0, 1))
        self.decode([invalid], '--presentation', '0', reject=True)
        no_custom_flag = mix_au(self.cores[:2], (None, Matrix(61, IDENTITY, mode=3, custom=135)))
        self.decode([no_custom_flag], '--presentation', '0', reject=True)

    def test_drc_rev2_without_local_mix_layout(self):
        # Table 7-7. Only ExSS 1 carries the mix layout. ExSS 0 sends
        # fresh Rev2 coefficients even when it inherits its static fields.
        codes = ((103, 151), (139, 115), (127, 103))
        units = []
        for i, (a, b) in enumerate(zip(self.cores, self.alt)):
            desc, payload = asset(a, static=not i)
            desc += bits((1, 0), (1, 1), (4, 1), (8, codes[i][0]), (8, codes[i][1]))
            base = multiplex([(desc, payload)], order=(0,), masks=(1,), links=(0,), static=not i)
            units.append(base + substream((b,), (Direct(61),), (1, 1)))
        levels = (-6, 6, 3, -3, 0, -6)
        expected = [tuple(x * drc_gain(levels[i // 256]) + y for x, y in zip(u, v))
                    for i, (u, v) in enumerate(zip(self.source(self.cores), self.source(self.alt)))]
        self.check_drc(self.compare(units, expected, mask=0x101), 1, rev2=1)

    def test_drc_selected_assets(self):
        # Both programmes use asset 2. Only the second programme also needs
        # the damaged descriptor of asset 0, which precedes both good assets.
        def unit(version, codes):
            return mix_au(self.cores, (None, None, Direct(61)), masks=(6, 5),
                          rev2=(codes, (151, 103), None), versions=(version, 1, 1))

        reference = self.decode([unit(1, (103, 151))], '--presentation', '0')
        self.decode([unit(1, (103, 151))], '--presentation', '1')
        for version, codes in ((0, (103, 151)), (1, (103,))):
            with self.subTest(version=version):
                damaged = unit(version, codes)
                self.assertEqual(self.decode([damaged], '--presentation', '0'), reference)
                self.decode([damaged], '--presentation', '1', reject=True)
                check = subprocess.run([args.streams, 'inspect', 'dts', self.root / 'mix.dts'],
                                       capture_output=True)
                self.assertEqual(check.returncode, 1, check.stdout)

    def test_drc_multiple_stages(self):
        # A custom code at the third stage scales the entire sum. For a
        # main-only request the two lower assets retain their own curves.
        a, b, c = self.cores
        reference = list(zip(self.source([a]), self.source([b]), self.source([c])))

        def unit(last, lower_codes):
            return mix_au((a, b, c), (None, Matrix(61, IDENTITY), last), masks=(7,),
                          order=(1, 2, 0), drc=(*lower_codes, 151))

        custom = unit(Matrix(61, IDENTITY, mode=3, custom=115), (103, 139))
        want = [tuple((x + y + z) * drc_gain(-3) for x, y, z in zip(*t)) for t in reference]
        self.check_drc(self.compare([custom], want, mask=7), 0, custom=4)
        main = Matrix(61, IDENTITY, mode=0, limit=7)
        want = [tuple((x + y) * drc_gain(-6) + z for x, y, z in zip(*t)) for t in reference]
        self.check_drc(self.compare([unit(main, (103, 103))], want, mask=7), 3)
        want = [tuple(x * drc_gain(-6) + y * drc_gain(3) + z for x, y, z in zip(*t)) for t in reference]
        self.check_drc(self.compare([unit(main, (103, 139))], want, mask=7), 3)

    def test_drc_distinct_lower_curves(self):
        # Active IDs 0, 2, 3, 4. The first two are routed differently.
        # The second contribution has no DRC of its own. The unused ID 1
        # must affect neither the cumulative limits nor the reported masks.
        a, b, c = self.cores
        streams = (self.cores, self.alt, (c, a, b), (b, a, c))
        sources = tuple(self.source(stream) for stream in streams)
        for custom in (False, True):
            middle = (Matrix(55, IDENTITY, mode=3, custom=119) if custom else
                      Matrix(55, IDENTITY, mode=2, limit=2))
            stages = (None, Matrix(61, IDENTITY, mode=0, limit=7),
                      Matrix(49, ((0, 61), (61, 0)), mode=0, limit=4),
                      middle, Matrix(61, IDENTITY, mode=0, limit=5))
            units = [mix_au((x, a, y, z, w), stages, masks=(29,),
                            order=(4, 0, 3, 1, 2) if i == 1 else (1, 2, 4, 3, 0),
                            drc=(None, 151, None, 139, 95),
                            rev2=((103, 151), None, None, None, None))
                     for i, (x, y, z, w) in enumerate(zip(*streams))]
            for request in (0, 66):
                with self.subTest(custom=custom, request=request):
                    first = min(request, 60)
                    second = min(request, 30) if not custom else 0
                    third = min(request, 75)
                    common = drc_gain(-2, request) if custom else 1
                    want = []
                    for i, (p, q, r, s) in enumerate(zip(*sources)):
                        db = (-6, 6)[i // 256 % 2]
                        # Apply the successive matrices independently to
                        # each source and use the stage's own capped gain.
                        primary = (gain(-6) / 32768 * drc_gain(db, first) * drc_gain(db, second) *
                                   drc_gain(db, third))
                        added = drc_gain(3, second) * drc_gain(3, third)
                        want.append(tuple(((x * primary + y) * gain(-3) / 32768 + z * added) * common + w
                                          for x, y, z, w in zip(p, reversed(q), r, s)))
                    self.check_drc(self.compare(units, want, mask=29, percent=request),
                                   9 if request else 0, rev2=1 if request else 0,
                                   custom=8 if request and custom else 0, percent=request)

    def test_drc_inherited_multi_stage_matrix(self):
        # A missing matrix carries over routing only. The default mode 2
        # applies each incoming asset's own curve at each subsequent stage.
        a, b, c = self.cores
        streams = (self.cores, self.alt, (c, a, b))
        controls = (None, Matrix(61, IDENTITY), Matrix(61, IDENTITY))
        units = [mix_au(inputs, (None,) * 3 if i else controls, masks=(7,), drc=(103, 139, 151))
                 for i, inputs in enumerate(zip(*streams))]
        expected = []
        for i, sample in enumerate(zip(*(self.source(stream) for stream in streams))):
            p = 100 if i >= 512 else 0
            expected.append(tuple(x * drc_gain(-6, p) ** 2 + y * drc_gain(3, p) ** 2 + z * drc_gain(6, p)
                                  for x, y, z in zip(*sample)))
        self.check_drc(self.compare(units, expected, mask=7), 7)

    def test_drc_options(self):
        src, dst = self.root / 'drc.dts', self.root / 'drc.f32'
        src.write_bytes(b''.join(drc_mix(self.cores)))
        for mode, value in [('mix', '-1'), ('mix', '101'), ('mix', '1.5'), ('core', '15')]:
            with self.subTest(mode=mode, value=value):
                cmd = [args.streams, 'decode', 'dts-' + mode, src, dst, '--presentation', '0', '--mix-drc', value]
                proc = subprocess.run(cmd, capture_output=True)
                self.assertEqual(proc.returncode, 2, proc.stderr)
                self.assertFalse(dst.exists())
                if args.cli:
                    cmd = [args.cli, 'inspect', src, '--dts-native-' + mode, '--presentation', '0',
                           '--dts-mix-drc', value]
                    proc = subprocess.run(cmd, capture_output=True)
                    self.assertEqual(proc.returncode, 2, proc.stderr)

    def test_legacy_core_drc(self):
        # First AU uses Core RANGE, second has a Rev2 AUX update, and
        # the third supplies ExSS Rev2 as well. Each overrides its predecessor.
        main, extra = self.source(self.cores), self.source(self.alt)
        coded = [core_range(au, (139, 103)) for au in self.cores]
        self.assertEqual(self.source(coded), main)  # Standalone Core keeps its level.
        matrix = Matrix(61, IDENTITY, mode=0, limit=7)
        units = []
        for i, (a, b) in enumerate(zip(coded, self.alt)):
            primary = core_aux(a, (87, 143)) if i else a
            units.append(mix_au((primary, b), (None, matrix), rev2=((151, 123), None) if i == 2 else None))
        levels = (3, -6, -10, 4, 6, -1)
        expected = [tuple(x * drc_gain(levels[i // 256]) + y for x, y in zip(u, v))
                    for i, (u, v) in enumerate(zip(main, extra))]
        self.check_drc(self.compare(units, expected), 1, rev2=1)

    def test_core_aux_drc(self):
        # An ES downmix in the primary applies its own -6 dB factor to
        # the secondary. This adjustment survives zero requested DRC.
        matrix = Matrix(61, IDENTITY, mode=0, limit=7)
        main, extra = self.source(self.cores), self.source(self.alt)
        for override, percent in ((False, 100), (True, 100), (False, 0)):
            with self.subTest(override=override, percent=percent):
                rev2 = ((115, 127), None) if override else None
                units = [mix_au((core_aux(a, (103, 151), 192), b), (None, matrix), rev2=rev2)
                         for a, b in zip(self.cores, self.alt)]
                expected = []
                for i, (u, v) in enumerate(zip(main, extra)):
                    db = ((-3, 0) if override else (-6, 6))[i // 256 % 2]
                    expected.append(tuple(x * drc_gain(db, percent) + y * gain(-6) / 32768 for x, y in zip(u, v)))
                used = int(percent != 0)
                self.check_drc(self.compare(units, expected, percent=percent), used, rev2=used, percent=percent)

    def test_drc_rev2_high_rate(self):
        # Rev2 runs on the ExSS clock. An interval spans 512 samples
        # at 96 kHz or 1024 at 192 kHz, even though both encode two gains.
        matrix = Matrix(0, IDENTITY, mode=1, limit=7)
        for rate in (96000, 192000):
            with self.subTest(rate=rate):
                ma = hd(self.root / f'ma-{rate}.dts').samples
                _, pcm = self.decode(ma, mode='xll-core')
                units = []
                for base, xll in map(split, ma):
                    source = asset(base, kind=21, static=False, extra=xll)
                    units.append(mix_au((source, source), (None, matrix), rates=(rate, rate),
                                        rev2=(None, (79, 127))))
                ticks = 512 * rate // 48000
                expected = [tuple(x * drc_gain(-12 if i % ticks < ticks // 2 else 0) for x in frame)
                            for i, frame in enumerate(frames(pcm))]
                report = self.compare(units, expected, rate=rate, ticks=ticks)
                self.check_drc(report, 2, rev2=2)

    def test_lossless_and_high_resolution_sources(self):
        # Keep the MA asset's low-band Core history through a residual
        # in AU 2. The independent XLL input must never borrow that Core.
        main = hd(self.root / 'ma-stereo.dts').samples[:3]
        independent = (self.root / 'xll-stereo.dts').read_bytes()
        extra = asset(b'', kind=17, static=False, extra=split(independent)[1])
        _, right = self.decode((independent,) * 3, mode='xll')
        _, left = self.decode(main, mode='xll-core')
        units = []
        for i, (base, xll) in enumerate(map(split, main)):
            primary = asset(base, kind=21, static=False, extra=xll)
            units.append(mix_au((primary, extra), (None, Direct(61)), order=(i % 2, 1 - i % 2)))
        self.compare(units, [(l + a, r + b) for (l, r), (a, b) in zip(frames(left), frames(right))])

        # A 7.1 HRA bed with XXCH combines with the 2.0 commentary by role.
        main = hd(self.root / 'xxch-5.dts').samples
        _, reference = self.decode(main, mode='hra')
        for supplement, samples in ((self.cores, self.source(self.cores)), ((extra,) * 3, frames(right))):
            units = []
            for (base, xxch), aux in zip(map(split, main), supplement):
                primary = asset(base, kind=20, static=False, extra=xxch)
                units.append(mix_au((primary, aux), (None, Direct(61)), layouts=(0x84b,), channels=(8, 2)))
            expected = [(a[0] + l, a[1] + r, *a[2:]) for a, (l, r) in zip(frames(reference, 8), samples)]
            self.compare(units, expected)

    def check_xll(self, report, assets, *, core=0, muted=0, faded=0, counts=(0, 0, 0)):
        masks = report['exss_xll']
        self.assertEqual((masks['asset_mask'], masks['core_mask'], masks['muted_mask'], masks['fade_in_mask']),
                         (assets, core, muted, faded))
        self.assertEqual((report['fallback_units'], report['xll_muted_units'], report['xll_fade_in_units']),
                         counts)

    def test_delayed_ma(self):
        # Only asset 0 needs its compatible Core at startup. Both lossless
        # copies use the current Core reference for the residual in AU 2.
        ma = hd(self.root / 'ma-stereo.dts').samples
        core = self.source([split(ma[0])[0]])
        lossless = frames(self.decode(ma, mode='xll-core')[1])
        expected = [(l + a, r + b) for (l, r), (a, b) in zip(core + lossless[512:], lossless)]
        for external in (False, True):
            with self.subTest(external=external):
                units = delayed_mix(ma, external=external)
                self.check_xll(self.compare(units, expected), 3, core=1, counts=(1, 0, 0))
                self.check_xll(self.compare(units, expected[512:], preroll=1), 3)
                self.decode(units[:1], '--presentation', '0', reject=True)

    def test_wider_lossless_bed(self):
        # A 5.1 compatible Core cannot feed the declared 7.1 mix matrix.
        # The stereo commentary still advances through the initial AU.
        ma = hd(self.root / 'fixed.dts').samples
        main = frames(self.decode(ma, mode='xll-core')[1], 8)
        expected = [(u[0] + l, u[1] + r, *u[2:]) for u, (l, r) in zip(main, self.source(self.cores))]
        units = [mix_au(pair, (None, Direct(61)), channels=(8, 2), layouts=(0x84b,))
                 for pair in zip(xll_parts(ma), self.cores)]
        self.decode(units, '--presentation', '0', reject=True)
        self.check_xll(self.compare(units, expected[512:], preroll=1), 1)

    def test_delayed_core_downmix_level(self):
        # The ES scale describes only the compatible signal. Keep the
        # same AUX bytes in the Core when the full bed becomes available.
        ma = hd(self.root / 'ma-stereo.dts').samples[:3]
        encoded = [core_aux(split(u)[0], (127, 127), 192) + u[192:] for u in ma]
        units = [mix_au(pair, (None, Direct(61))) for pair in zip(xll_parts(encoded), self.cores)]
        reference = self.source([split(ma[0])[0]]) + frames(self.decode(ma, mode='xll-core')[1])[512:]
        expected = [tuple(x + y * (gain(-6) / 32768 if i < 512 else 1) for x, y in zip(a, b))
                    for i, (a, b) in enumerate(zip(reference, self.source(self.cores)))]
        self.check_xll(self.compare(units, expected, percent=0), 1, core=1, counts=(1, 0, 0))

    def test_ma_stream_switch(self):
        # Discard the pending XLL header on a switch, but keep the filter
        # state of the lossy asset for the first complete residual in AU 2.
        ma = hd(self.root / 'ma-stereo.dts').samples[:3]
        parts = xll_parts(ma)[:1] + xll_parts(ma[1:], buffered=False, stream_id=3)
        units = [mix_au(pair, (None, Direct(61))) for pair in zip(self.cores, parts)]
        core = self.source([split(u)[0] for u in ma[:2]])
        lossless = frames(self.decode(ma, mode='xll-core')[1])
        expected = [(l + a, r + b) for (l, r), (a, b)
                    in zip(self.source(self.cores), core + lossless[1024:])]
        self.check_xll(self.compare(units, expected), 2, core=2, counts=(2, 0, 0))

    def test_independent_xll_delays(self):
        # Asset 0 primes at AU 0 for AU 1. Asset 2 supplies a split header
        # across three AUs, so its first waveform is due one AU later.
        ma = hd(self.root / 'ma-stereo.dts').samples
        first = xll_parts((ma[0], ma[1], ma[3]), kind=17)
        standalone = (self.root / 'xll-stereo.dts').read_bytes()
        second = split(standalone)[1]
        units = []
        for i, data in enumerate((second[:4], second[4:12], second[12:])):
            extra = asset(b'', kind=17, static=False, delay=2, offset=None if i else 0, extra=data)
            units.append(mix_au((first[i], self.cores[i], extra), (None, None, Direct(61)),
                                masks=(5, 2), order=(2, 1, 0) if i == 1 else (0, 1, 2)))
        main = frames(self.decode(ma, mode='xll-core')[1])
        aux = frames(self.decode([standalone], mode='xll')[1])
        expected = ((0., 0.),) * 512 + main[512:1024] + tuple(
            (l + a, r + b) for (l, r), (a, b) in zip(main[1536:], aux))
        self.check_xll(self.compare(units, expected, mask=5), 5, muted=5, counts=(0, 1, 0))
        self.check_xll(self.compare(units, expected[512:], mask=5, preroll=1), 5, muted=4)
        # Asset 0 already decoded a complete frame. The other active input
        # must still complete by EOF and provide all its bytes when due.
        self.decode(units[:2], '--presentation', '0', reject=True)
        short = asset(b'', kind=17, static=False, offset=None, extra=second[12:-8])
        units[2] = mix_au((first[2], self.cores[2], short), (None, None, Direct(61)), masks=(5, 2))
        self.decode(units, '--presentation', '0', reject=True)

    def test_xll_stream_switch(self):
        # A standalone transition mutes only the switched input and fades
        # it back over the next AU. A separate lossy input keeps playing.
        xll = (self.root / 'xll-stereo.dts').read_bytes()
        parts = (xll_parts([xll], kind=17, buffered=False) +
                 xll_parts([xll, xll], kind=17, buffered=False, stream_id=1))
        wave = frames(self.decode([xll], mode='xll')[1])
        faded = tuple((l * i / 511, r * i / 511) for i, (l, r) in enumerate(wave))
        signal = wave + ((0., 0.),) * 512 + faded
        for both in (False, True):
            with self.subTest(both=both):
                main = parts if both else self.cores
                units = [mix_au(pair, (None, Direct(61))) for pair in zip(main, parts)]
                expected = [(l + a, r + b) for (l, r), (a, b)
                            in zip(signal if both else self.source(main), signal)]
                mask = 3 if both else 2
                self.check_xll(self.compare(units, expected), mask, muted=mask, faded=mask,
                               counts=(0, 1, 1) if both else (0, 0, 0))
                if args.cli:
                    src = self.root / 'switched.dts'
                    src.write_bytes(b''.join(units))
                    report = rows(subprocess.check_output([args.cli, 'inspect', src, '--dts-native-mix',
                                                           '--presentation', '0'], text=True))
                    decoded = [r for r in report if r['type'] == 'frame']
                    self.assertEqual([(r['base_decoded'], r['xll_muted'], r['xll_fade_in']) for r in decoded],
                                     [(True, False, False), (not both, both, False), (True, False, both)])
                    self.assertEqual([r['exss_xll']['muted_mask'] for r in decoded], [0, mask, 0])
                    self.assertEqual([r['exss_xll']['fade_in_mask'] for r in decoded], [0, 0, mask])

    def test_high_rate_preroll(self):
        # AU 0 alone carries the cross-feed matrix. Later AUs inherit the
        # routes but use default DRC limits and their own frame coefficients.
        matrix = Matrix(49, ((0, 61), (61, 0)), limit=1)
        percent = 35
        for clock, factor in product((32000, 44100, 48000), (2, 4)):
            rate = clock * factor
            ticks = 512 * factor
            ma = hd(self.root / f'ma-{rate}.dts').samples
            reference = frames(self.decode(ma, mode='xll-core')[1])[ticks:]
            scale = gain(-6) / 32768 * drc_gain(-6, percent)
            send = drc_gain(3, percent)
            expected = [(l * scale + r * send, r * scale + l * send) for l, r in reference]
            for delayed in (0, 1):
                with self.subTest(rate=rate, delayed=delayed):
                    parts = [xll_parts(ma, buffered=n == delayed) for n in (0, 1)]
                    units = [mix_au(pair, (None, matrix if i == 0 else None), clock=clock, rates=(rate, rate),
                                    drc=(127, 127) if i == 0 else (103, 139), order=(i % 2, 1 - i % 2))
                             for i, pair in enumerate(zip(*parts))]
                    self.decode(units, '--presentation', '0', reject=True)
                    report = self.compare(units, expected, rate=rate, ticks=ticks, preroll=1, percent=percent)
                    self.check_xll(report, 3)
                    self.check_drc(report, 3, percent=percent)

    def test_resampled_xll_wait(self):
        # Both standalone assets wait through AU 0. The converter's
        # lookahead must keep the entire reported mute silent.
        low = (self.root / 'xll-stereo.dts').read_bytes()
        high = self.high_units()
        low_pcm = frames(self.decode([low] * 2, mode='xll')[1])
        high_pcm = frames(self.decode(high, mode='xll')[1])
        down = resample(high_pcm[1024:], 96000, 48000)
        assets = (xll_parts([low] * 3, kind=17), xll_parts(high, kind=17))
        units = [mix_au(pair, (None, Direct(61)), rates=(48000, 96000)) for pair in zip(*assets)]
        audible = [(l + a, r + b) for (l, r), (a, b) in zip(low_pcm, down)]
        expected = [(0., 0.)] * 512 + audible
        report = self.compare(units, expected, lookahead=40, relative=1e-6)
        self.check_xll(report, 3, muted=3, counts=(0, 1, 0))
        report = self.compare(units, audible, preroll=1, lookahead=40, relative=1e-6)
        self.check_xll(report, 3)

    def test_resampled_ma_preroll(self):
        # A 48 kHz compatible Core cannot supply the waiting 96 kHz MA
        # voice. Another 96 kHz voice already has real filter history.
        ma = hd(self.root / 'ma-96000.dts').samples
        high = self.high_units()
        assets = (self.cores, xll_parts(ma), xll_parts(high, kind=17, buffered=False))
        controls = (None, Matrix(0, IDENTITY), Matrix(61, ((0, 61), (61, 0)), mode=1, limit=7))
        units = [mix_au(triple, controls, rates=(48000, 96000, 96000), masks=(7,),
                        order=(2, 1, 0) if i == 1 else (0, 1, 2), drc=(None, None, 103 if i == 1 else 127))
                 for i, triple in enumerate(zip(*assets))]
        self.decode(units, '--presentation', '0', reject=True)
        left = resample(frames(self.decode(ma, mode='xll-core')[1])[1024:], 96000, 48000)
        right = resample(frames(self.decode(high, mode='xll')[1]), 96000, 48000)[512:]
        expected = [tuple(x + y * drc_gain(-6 if i < 512 else 0) for x, y in zip(a, reversed(b)))
                    for i, (a, b) in enumerate(zip(left, right))]
        report = self.compare(units, expected, mask=7, preroll=1, lookahead=40, relative=1e-6)
        self.check_xll(report, 6)
        self.check_drc(report, 4)

    def high_units(self):
        data = (self.root / 'xll-96.dts').read_bytes()
        size = len(data) // 3
        return [data[i:i + size] for i in range(0, len(data), size)]

    def test_resampled_voices(self):
        # Same reference clock and duration, 48 and 96 kHz voices. The
        # primary sets the output rate. The reference converts the whole
        # programme offline with silence on both sides, so the decoder's
        # one-AU hold, its drain and its seek history must all disappear.
        high = self.high_units()
        parts = xll_parts(high, kind=17, buffered=False)
        lossless = frames(self.decode([b''.join(high)], mode='xll')[1])
        core = self.source(self.cores)
        self.assertEqual((len(lossless), len(core)), (3072, 1536))
        # Below -120 dB of the programme peak. Each case also checks the
        # PCM after one more preroll AU, bit for bit.
        bound = 1e-6
        down, up = resample(lossless, 96000, 48000), resample(core, 48000, 96000)
        for scaled in (False, True):
            # A main scale ramp from unity to zero in AU 1 runs on the output clock.
            control = [Direct(61 if not scaled or i == 0 else 0) for i in range(3)]
            def main(n, ticks):
                return max(0, min(1, 2 - n / ticks)) if scaled else 1
            with self.subTest(primary=48000, scaled=scaled):
                units = [mix_au(pair, (None, control[i]), rates=(48000, 96000))
                         for i, pair in enumerate(zip(self.cores, parts))]
                expected = [tuple(x * main(n, 512) + y for x, y in zip(a, b))
                            for n, (a, b) in enumerate(zip(core, down))]
                self.compare(units, expected, lookahead=40, relative=bound)
                self.compare(units, expected[512:], preroll=1, lookahead=40, relative=bound)
                self.compare(units, expected[1024:], preroll=2, lookahead=40, relative=bound)
            with self.subTest(primary=96000, scaled=scaled):
                units = [mix_au(pair, (None, control[i]), rates=(96000, 48000))
                         for i, pair in enumerate(zip(parts, self.cores))]
                expected = [tuple(x * main(n, 1024) + y for x, y in zip(a, b))
                            for n, (a, b) in enumerate(zip(lossless, up))]
                self.compare(units, expected, rate=96000, ticks=1024, lookahead=80, relative=bound)
                self.compare(units, expected[1024:], rate=96000, ticks=1024, preroll=1, lookahead=80,
                             relative=bound)
        # One AU is a complete programme. The drain alone delivers it.
        units = [mix_au((self.cores[0], parts[0]), (None, Direct(61)), rates=(48000, 96000))]
        expected = [tuple(x + y for x, y in zip(a, b))
                    for a, b in zip(core[:512], resample(lossless[:1024], 96000, 48000))]
        self.compare(units, expected, lookahead=40, relative=bound)

    def stereo_reference(self, units, mode, rate, samples):
        info, data = self.decode(units, mode=mode)
        self.assertEqual((info['sample_rate'], info['frames'], info['channels']), (rate, samples * len(units), 2))
        pcm = frames(data)
        self.assertTrue(all(any(plane) for plane in zip(*pcm)))
        return pcm

    def check_rate_pairs(self, clock, duration, parts, pcm, pairs, counts):
        # One AU is delivered by finish() alone. The longer programme also
        # needs lookahead at each internal boundary and history after preroll.
        radius = 72 if clock == 44100 else 40
        converted, leads = {}, {}
        for rate, other in pairs:
            ticks = duration * rate // clock
            leads[rate, other] = radius * max(1, rate // other)
            # 11.025 kHz has a Core SFREQ code only. The preceding Core
            # provides ID 0, so only ID 1 has an ExSS descriptor.
            external = rate == 11025
            for count in counts:
                with self.subTest(primary=rate, extra=other, aus=count):
                    units = [(main if external else b'') +
                             mix_au((main, aux), (None, Direct(61)), clock=clock, ticks=duration,
                                    rates=(rate, other), order=(1,) if external else None)
                             for main, aux in zip(parts[rate][:count], parts[other])]
                    extra = resample(pcm[other][:count * duration * other // clock], other, rate)
                    expected = [(l + a, r + b) for (l, r), (a, b) in zip(pcm[rate], extra)]
                    if count == len(parts[other]):
                        converted[rate, other] = extra
                    self.compare(units, expected, rate=rate, ticks=ticks,
                                 lookahead=leads[rate, other], relative=1e-6)
        return converted, leads

    def core_ma_sources(self, clock, duration):
        # Each MA asset has an XLL residual in AU 1. A 256-sample Core
        # at 1/4 rate needs 1024 ticks, twice the ordinary AU duration.
        suffix = '-ticks-1024' if duration == 1024 else ''
        sources = {hz: hd(self.root / f'ma-{hz}{suffix}.dts').samples for hz in (2 * clock, 4 * clock)}
        sources[clock] = tuple(split(au)[0] for au in sources[2 * clock])
        half = tuple(low_rate_core(c, clock // 2) for c in self.cores)
        if duration == 1024:
            half = tuple(joined_core((a, b)) for a, b in zip(half, half[1:] + half[:1]))
            sources[clock // 4] = tuple(low_rate_core(c, clock // 4) for c in self.cores)
        sources[clock // 2] = half
        parts, pcm = {}, {}
        for hz, units in sources.items():
            parts[hz] = units if hz <= clock else xll_parts(units, buffered=False)
            mode = 'core' if hz <= clock else 'xll-core'
            pcm[hz] = self.stereo_reference(units, mode, hz, duration * hz // clock)
        return parts, pcm

    def test_resampled_families(self):
        for clock in (32000, 44100, 48000):
            with self.subTest(clock=clock):
                self.check_resampled_family(clock)

    def check_resampled_family(self, clock):
        parts, pcm = self.core_ma_sources(clock, 512)
        converted, leads = self.check_rate_pairs(clock, 512, parts, pcm, permutations(parts, 2), (1, 3))

        # With a 2x or 4x primary the two converters need different
        # lookahead. Swap their logical IDs and rotate the descriptor order.
        # The last stage swaps L/R and changes its Rev2 curve on the drain.
        controls = (None, Matrix(61, IDENTITY), Matrix(61, ((0, 61), (61, 0)), mode=1, limit=7))
        orders = ((0, 1, 2), (2, 0, 1), (1, 2, 0))
        for rate, first, last in permutations((clock, 2 * clock, 4 * clock)):
            rates = (rate, first, last)
            with self.subTest(rates=rates):
                ticks = 512 * rate // clock
                ahead = max(leads[rate, first], leads[rate, last])
                units = [mix_au(triple, controls, clock=clock, rates=rates, masks=(7,), order=orders[i],
                                rev2=(None, None, (127, 139) if i == 2 else (103, 127)))
                         for i, triple in enumerate(zip(*(parts[hz] for hz in rates)))]
                expected = []
                voices = pcm[rate], converted[rate, first], converted[rate, last]
                for n, (a, b, c) in enumerate(zip(*voices)):
                    db = (-6, 0, -6, 0, 0, 3)[2 * n // ticks]
                    expected.append(tuple(x + y + z * drc_gain(db) for x, y, z in zip(a, b, reversed(c))))
                for skip in (0, 2):
                    report = self.compare(units, expected[skip * ticks:], rate=rate, ticks=ticks,
                                          mask=7, preroll=skip, lookahead=ahead, relative=1e-6)
                    self.check_drc(report, 4, rev2=4)
                    self.check_xll(report, 7 ^ (1 << rates.index(clock)))

    def test_resampled_quarter_rate(self):
        # All 1/4-rate pairs through 16:1. The external 11.025 kHz Core
        # is always the lowest logical asset and fixes the output rate.
        for clock in (32000, 44100, 48000):
            with self.subTest(clock=clock):
                parts, pcm = self.core_ma_sources(clock, 1024)
                pairs = (pair for pair in permutations(parts, 2) if clock // 4 in pair and pair[1] != 11025)
                self.check_rate_pairs(clock, 1024, parts, pcm, pairs, (3,))

    def test_half_group_drc(self):
        # At 512 ticks, RANGE changes once per two AUs of the slow voice.
        # A one-AU XLL delay ends halfway through the first such group.
        levels = (-6, 3, -3)
        matrix = Matrix(61, IDENTITY, limit=7)
        for clock in (32000, 48000):
            low, high = clock // 4, clock * 2
            cores = tuple(low_rate_core(core_range(c, (127 + 4 * db, 127)), low)
                          for c, db in zip(self.cores, levels))
            slow = core_parts(joined_core(cores[:2]), 4, mix=True) + core_parts(cores[2], 2, mix=True)
            ma = hd(self.root / f'ma-{high}.dts', repeat=2).samples
            fast = alignment_parts(ma, 2, rate=high, buffered=True, mix=True)
            _, decoded = self.decode(ma, mode='xll-core')
            # The delayed high-rate asset has no compatible PCM on its
            # declared clock during preroll. Core still primes its FIR.
            source = {low: self.source(cores), high: ((0., 0.),) * 1024 + frames(decoded)[1024:]}
            for main, extra, rate, other in ((slow, fast, low, high), (fast, slow, high, low)):
                with self.subTest(primary=rate, secondary=other):
                    units = tuple(mix_au(pair, (None, matrix), clock=clock, rates=(rate, other),
                                         order=(i % 2, 1 - i % 2)) for i, pair in enumerate(zip(main, extra)))
                    ticks = 512 * rate // clock
                    converted = resample(source[other], other, rate)
                    a, b = (source[rate], converted) if rate == low else (converted, source[rate])
                    expected = [tuple(x * drc_gain(levels[i // (2 * ticks)]) + y for x, y in zip(u, v))
                                for i, (u, v) in enumerate(zip(a, b))]
                    report = self.compare(units, expected[ticks:], rate=rate, ticks=ticks, preroll=1,
                                          lookahead=40 * (rate // low), relative=1e-6)
                    self.check_drc(report, 1 if rate == low else 2)
                    self.check_xll(report, 2 if rate == low else 1)
                    self.decode(units[:-1], '--presentation', '0', '--preroll', '1', reject=True)

    def test_half_group_lfe(self):
        # Each 128-sample interval uses two successive LFF=2 samples.
        # A 48 kHz stereo voice contributes only to the front pair.
        core = low_rate_core(self.surround[0], 12000, subframes=2)
        slow = core_parts(core, 4, mix=True)
        ma = hd(self.root / 'ma-stereo.dts').samples
        units = tuple(mix_au(pair, (None, Direct(61)), channels=(6, 2), layouts=(15,), rates=(12000, 48000))
                      for pair in zip(slow, xll_parts(ma, buffered=False)))
        main = self.source((core,))
        aux = frames(self.decode(ma, mode='xll-core')[1])
        expected = [(l + a, r + b, *rest) for (l, r, *rest), (a, b) in zip(main, resample(aux, 48000, 12000))]
        self.assertTrue(any(sample[3] for sample in main))
        self.compare(units, expected, ticks=128, rate=12000, lookahead=40, relative=1e-6)

    def test_resampled_express(self):
        if not (self.root / 'express.dts').exists():
            self.skipTest('requires native LBR tables')
        # Each Express frame spans 4096 ticks, even at 1/2 and 1/4 rate.
        for rates in ((8000, 16000, 32000), (22050, 44100), (12000, 24000, 48000)):
            clock = rates[-1]
            parts, pcm = {}, {}
            for hz in rates:
                unit = wrap(tonal(2), groups=2, sample_code=RATE_FIELDS[hz][0])
                parts[hz] = (lbr(unit),) * 2
                pcm[hz] = self.stereo_reference((unit,) * 2, 'express', hz, 4096 * hz // clock)
            self.check_rate_pairs(clock, 4096, parts, pcm, permutations(rates, 2), (2,))
            if clock == 48000:
                # A 4096-tick MA spans the same interval as a complete LBR frame.
                ma = hd(self.root / 'ma-ticks-4096.dts').samples[:2]
                parts[clock] = xll_parts(ma, buffered=False)
                pcm[clock] = self.stereo_reference(ma, 'xll-core', clock, 4096)
                self.check_rate_pairs(clock, 4096, parts, pcm, ((48000, 12000), (24000, 48000)), (2,))

    def test_extended_express(self):
        if not (self.root / 'express.dts').exists():
            self.skipTest('requires native LBR tables')
        # On a 32 kHz reference clock both 32 kHz ordinary and 24 kHz
        # extended frames span 4096 ticks. Isolate the converted stereo pair
        # and then send it to C and LFE of a 5.1 mix in Table 7-10 order.
        def parts(hz, flags):
            return [lbr(wrap(tonal(2), groups=2, flags=flags, sample_code=RATE_FIELDS[hz][0], init=init),
                        distance=2) for init in (2, 0, 1)]

        regular = parts(32000, 0x14)
        extended = parts(24000, 0x0c)

        def programme(aux):
            return [mix_au(pair, (None, Matrix(0, IDENTITY)), clock=32000, rates=(32000, 24000), ticks=4096)
                    for pair in zip(regular, aux)]

        direct = frames(self.decode(programme(extended), '--presentation', '0')[1])
        self.assertTrue(any(l != r for l, r in direct))
        bed = wrap(content(), sample_code=RATE_FIELDS[32000][0])
        main = frames(self.decode([bed] * 3, mode='express')[1], 6)
        matrix = Matrix(61, ((61, 0, 0, 0, 0, 0), (0, 0, 0, 0, 0, 61)))
        units = [mix_au((lbr(bed), aux), (None, matrix), clock=32000, rates=(32000, 24000),
                        channels=(6, 2), layouts=(15,), ticks=4096) for aux in extended]
        expected = [(l, r, c + a, lfe + b, ls, rs) for (l, r, c, lfe, ls, rs), (a, b) in zip(main, direct)]
        self.compare(units, expected, rate=32000, ticks=4096, lookahead=54)
        # A regular 24 kHz frame spans only 2048 samples. Conversion may
        # never stretch it to match the duration of an extended frame.
        self.decode(programme(parts(24000, 0x14)), '--presentation', '0', reject=True)

    def test_resampled_invalid_clocks(self):
        # A valid conversion may not change the same voice's clock between AUs.
        high = xll_parts(self.high_units(), kind=17, buffered=False)
        stereo = xll_parts([(self.root / 'xll-stereo.dts').read_bytes()], kind=17, buffered=False)
        changed = [mix_au((self.cores[0], high[0]), (None, Direct(61)), rates=(48000, 96000)),
                   mix_au((self.cores[1], stereo[0]), (None, Direct(61)))]
        self.decode(changed, '--presentation', '0', reject=True)

        # Both are valid, decodable Core frames. The first lasts twice
        # the ExSS interval, the second uses a different clock family.
        ma = hd(self.root / 'ma-88200.dts').samples
        cores = tuple(split(au)[0] for au in ma)
        high = xll_parts(ma, buffered=False)
        for core, rate in ((joined_core(cores[:2]), 44100), (self.cores[0], 48000)):
            unit = mix_au((high[0], core), (None, Direct(61)), clock=44100, rates=(88200, rate))
            self.decode([unit], '--presentation', '0', reject=True)

    def test_resampled_core_groups(self):
        for clock in (32000, 44100, 48000):
            with self.subTest(clock=clock):
                self.check_resampled_core_groups(clock)

    def check_resampled_core_groups(self, clock):
        # The Core windows close after 2, 1, 4 and 8 AUs. The last group
        # is the largest, so its duration and DRC must come from the drain.
        high = hd(self.root / f'ma-{clock * 2}.dts', repeat=5).samples[:15]
        low = self.cores * 5 if clock == 48000 else tuple(split(au)[0] for au in high)

        def parts(source, periods, kind, rate):
            offset = 0
            for period in periods:
                yield from alignment_parts(source[offset:offset + period], period, kind=kind, rate=rate, mix=True)
                offset += period

        first = tuple(parts(low, (2, 1, 4, 8), 19, clock))
        second = tuple(parts(high, (2, 1, 2, 2, 4, 4), 21, clock * 2))
        # Decode each original, unsplit voice separately. The reference FIR
        # sees the entire programme, including every primed interval.
        a = self.source(low)
        b = frames(self.decode(high, mode='xll-core')[1])
        for primary, extra, main, aux, rate, other in (
                (first, second, a, b, clock, 2 * clock), (second, first, b, a, 2 * clock, clock)):
            ticks = 512 * rate // clock
            ahead = (72 if clock == 44100 else 40) * (rate // clock)
            units = [mix_au(pair, (None, Direct(0 if i % 2 else 61)), rates=(rate, other), clock=clock,
                            order=(i % 2, 1 - i % 2), drc=(103 if i == 0 else None, 139 if i == 14 else None))
                     for i, pair in enumerate(zip(primary, extra))]
            expected = []
            for n, (u, v) in enumerate(zip(main, resample(aux, other, rate))):
                i, t = divmod(n, ticks)
                scale = drc_gain(-6) if not i else (1 - t / ticks if i % 2 else t / ticks)
                send = drc_gain(3) if i == 14 else 1
                expected.append(tuple(x * scale + y * send for x, y in zip(u, v)))
            for skip, groups in ((0, 4), (1, 4), (2, 3), (6, 2), (7, 1), (14, 1)):
                with self.subTest(primary=rate, preroll=skip):
                    report = self.compare(units, expected[skip * ticks:], preroll=skip, rate=rate, ticks=ticks,
                                          lookahead=ahead, relative=1e-6)
                    self.check_drc(report, 2 if skip else 3)
                    self.check_xll(report, 2 if rate == clock else 1)
                    if skip < 14:
                        self.assertEqual((report['core_frames'], report['exss_core_max_aus']), (groups, 8))
            self.decode(units[:-1], '--presentation', '0', reject=True)

    def test_group_error_after_partial_preroll(self):
        first = alignment_parts(hd(self.root / 'ma-stereo.dts').samples[:4], 4, mix=True)
        second = alignment_parts(hd(self.root / 'ma-96000.dts', repeat=2).samples[:4], 4, rate=96000, mix=True)
        units = [mix_au(pair, (None, Direct(scale)), rates=(48000, 96000))
                 for pair, scale in zip(zip(first, second), (61, 62, 61, 61))]
        # The mix error becomes visible at the last fragment. Its source
        # starts after the primed fragment, at the first audible interval.
        error = self.decode(units, '--presentation', '0', '--preroll', '1', reject=True)
        self.assertEqual(error.strip(), f'byte {len(units[0])}: invalid_dts_mix_scale')

    def test_resampled_core_recovery(self):
        # One of the four intervals in the first group uses the compatible
        # Core. Priming it consumes its filter history and hides its fallback.
        low = hd(self.root / 'ma-stereo.dts', repeat=2).samples[:8]
        high = (self.high_units() * 3)[:8]
        main = self.source([split(low[0])[0]]) + frames(self.decode(low, mode='xll-core')[1])[512:]
        extra = frames(self.decode(high, mode='xll')[1])
        up = resample(main, 48000, 96000)
        parts = alignment_parts(low, 4, buffered=True, mix=True)
        units = [mix_au(pair, (None, Direct(61)), rates=(96000, 48000))
                 for pair in zip(xll_parts(high, kind=17, buffered=False), parts)]
        expected = [tuple(x + y for x, y in zip(a, b)) for a, b in zip(extra, up)]
        for skip in (0, 1):
            report = self.compare(units, expected[skip * 1024:], preroll=skip, rate=96000, ticks=1024,
                                  lookahead=80, relative=1e-6)
            self.check_xll(report, 3, core=0 if skip else 2, counts=(1 - skip, 0, 0))

    def test_express(self):
        path = self.root / 'express.dts'
        if not path.exists():
            self.skipTest('requires native LBR tables')
        primary = path.read_bytes()[:4096]
        alternate = wrap(tonal(2), groups=2)

        units = [mix_au((lbr(primary), lbr(alternate)), (None, Direct(49)), order=(i % 2, 1 - i % 2),
                        channels=(6, 2), layouts=(15,), ticks=4096) for i in range(3)]
        _, a = self.decode((primary,) * 3, mode='express')
        _, b = self.decode((alternate,) * 3, mode='express')
        expected = [tuple(x * gain(-6) / 32768 + y for x, y in zip(u, v + (0, 0, 0, 0)))
                    for u, v in zip(frames(a, 6), frames(b))]
        self.compare(units, expected, ticks=4096)

        # A 4096-tick LBR AU spans the maximum 16 Rev2 intervals.
        matrix = Matrix(61, ((0, 61, 0, 0, 0, 0), (0, 0, 61, 0, 0, 0)), mode=1, limit=7)
        codes = tuple(127 - 4 * n for n in range(16))
        long_au = mix_au((lbr(primary), lbr(alternate)), (None, matrix), channels=(6, 2),
                         layouts=(15,), ticks=4096, rev2=(None, codes))
        expected = [tuple(x + y * drc_gain(-(i // 256 % 16)) for x, y in zip(u, v + (0, 0, 0, 0)))
                    for i, (u, v) in enumerate(zip(frames(a, 6), frames(b)))]
        self.check_drc(self.compare([long_au] * 3, expected, ticks=4096), 2, rev2=2)

    def test_express_reentry(self):
        if not (self.root / 'express.dts').exists():
            self.skipTest('requires native LBR tables')
        # ID 2 receives its only initialization at AU 0. AU 4 starts
        # directly with an LBR chunk and needs the pending tonal envelopes.
        bed = wrap(tonal(2), groups=2)
        extra = [wrap(tonal(2, leaders=[i % 2]), groups=2, init=2 if i == 0 else i % 2)
                 for i in range(6)]
        masks = (7, 7, 3, 3, 7, 7)
        swap = Matrix(0, IDENTITY[::-1])

        def units(bad=None):
            result = []
            for i, (packet, mask) in enumerate(zip(extra, masks)):
                if bad == 'checksum' and i == 2:
                    packet = bytearray(packet)
                    packet[250] ^= 1
                controls = (None, Direct(0, secondary=False), Direct(0) if i < 2 else swap if i == 4 else None)
                if bad == 'controls' and i == 4:
                    controls = (*controls[:2], None)
                order = (0, 1) if bad == 'missing' and i == 2 else (i % 3, (i + 2) % 3, (i + 1) % 3)
                unit = mix_au((lbr(bed), lbr(bed), lbr(packet)), controls, order=order, ticks=4096, masks=(mask,))
                if bad == 'clock':
                    unit = with_timecode(unit, (i + int(i >= 3)) * 4096)
                result.append(unit)
            return result

        bed_pcm = frames(self.decode([bed] * 6, mode='express')[1])
        signal = frames(self.decode(extra, mode='express')[1])
        cut = 2 * 4096
        expected = signal[:cut] + bed_pcm[cut:2 * cut] + tuple(row[::-1] for row in signal[2 * cut:])
        self.compare(units(), expected, mask=7, ticks=4096, relative=0)
        self.compare(units(), expected[2 * cut:], mask=7, ticks=4096, relative=0, preroll=4)
        for bad in ('checksum', 'controls', 'missing', 'clock'):
            with self.subTest(bad=bad):
                inputs = units(bad)
                self.compare(inputs[:4], expected[:2 * cut], mask=7, ticks=4096, relative=0)
                self.decode(inputs, '--presentation', '0', reject=True)

    def test_express_first_declaration(self):
        if not (self.root / 'express.dts').exists():
            self.skipTest('requires native LBR tables')
        bed = wrap(tonal(2), groups=2)
        stem = [wrap(tonal(2, leaders=[n % 2]), groups=2, init=init)
                for n, init in enumerate((2, 0, 1, 0))]

        def packet(extra=None, selected=False):
            voices = [lbr(bed), lbr(bed)]
            if extra is not None:
                voices.append(lbr(extra))
            return mix_au(voices, (None, Direct(0, secondary=False), Direct(0)),
                          ticks=4096, masks=(7 if selected else 3,))

        start = [packet()] * 2
        main = frames(self.decode([bed] * 6, mode='express')[1])
        other = frames(self.decode(stem, mode='express')[1])
        # A new ID first appears at AU 2. Its decoder starts there even
        # when the programme makes its first contribution audible later.
        for delay in (0, 1):
            units = start + [packet(u, i >= delay) for i, u in enumerate(stem)]
            wanted = main[:(2 + delay) * 4096] + other[delay * 4096:]
            self.compare(units, wanted, mask=7, ticks=4096, relative=0)
            # The clock jumps as the ID is introduced. The new track
            # has no earlier samples to lose on either entry path.
            jumped = [with_timecode(u, 4096 * (i + int(i >= 2))) for i, u in enumerate(units)]
            self.compare(jumped, other[delay * 4096:], mask=7, ticks=4096, relative=0, preroll=2 + delay)

        # A continuation or sync word alone cannot initialize a new ID.
        for partial in stem[1:3]:
            self.decode(start + [packet(partial, True)], '--presentation', '0', reject=True)
            self.decode(start + [packet(partial), packet(stem[0], True)], '--presentation', '0', reject=True)
        damaged = bytearray(stem[1])
        damaged[256] ^= 1
        for gap in (packet(), packet(damaged)):
            prefix = start + [packet(stem[0], True), gap]
            self.decode(prefix, '--presentation', '0')
            self.decode(prefix + [packet(stem[0], True)], '--presentation', '0', reject=True)

    def test_segment_core_join_and_stage_order(self):
        # ID 2 first appears in AU 1. Its predictor, gain and send history
        # must follow it from the second to the first supplementary stage.
        a, b, c = self.cores
        controls = (None, Direct(61), Matrix(61, IDENTITY[::-1], mode=1, limit=7))
        units = [mix_au((a, b), controls[:2], masks=(3,)),
                 mix_au((b, c, a), controls, masks=(7,), order=(2, 0, 1), rev2=(None, None, (103, 139))),
                 mix_au((c, a, b), (None, None, Matrix(0, IDENTITY, mode=1, limit=7)), masks=(5,),
                        order=(1, 2, 0), rev2=(None, None, (139, 103)))]
        main, first, added = self.source(self.cores), self.source((b, c)), self.source((a, b))
        expected = []
        for i, stereo in enumerate(main):
            t = max(0, i - 1024) / 512
            prior = first[i] if i < 1024 else (0., 0.)
            new = added[i - 512] if i >= 512 else (0., 0.)
            level = drc_gain((-6, 3, 3, -6)[(i - 512) // 256], 50) if i >= 512 else 0
            expected.append(tuple((x + y) * (1 - t) + level * (u * t + v * (1 - t))
                                  for x, y, u, v in zip(stereo, prior, new, reversed(new))))
        report = self.compare(units, expected, mask=7, percent=50, relative=1e-6)
        self.check_drc(report, 4, rev2=4, percent=50)
        self.compare(units, expected[1024:], preroll=2, mask=5, percent=50, relative=1e-6)

    def test_returning_core(self):
        # ID 2 starts inactive and later returns with a new matrix. It
        # receives only a sync word in the first AU of every coded frame.
        # The other two tracks must still play one AU at a time in the gap.
        bed = (self.cores * 5)[:14]
        extra = (self.alt * 5)[:14]
        voice = tuple(reversed(extra))
        parts = (alignment_parts(voice[:4], 2, kind=19, mix=True) +
                 alignment_parts(voice[4:12], 8, kind=19, mix=True) +
                 alignment_parts(voice[12:], 2, kind=19, mix=True))
        masks = (3, 3, 7, 7) + (3,) * 8 + (7, 7)
        expected = []
        for i, (a, b, c) in enumerate(zip(self.source(bed), self.source(extra), self.source(voice))):
            if masks[i // 512] == 3:
                c = (0., 0.)
            elif i < 4 * 512:
                c = c[::-1]
            expected.append(tuple(x + y + z for x, y, z in zip(a, b, c)))
        for unmapped in ((), (2,)):
            units = []
            for i, values in enumerate(zip(bed, extra, parts)):
                route = Matrix(61, IDENTITY[::-1] if i == 2 else IDENTITY) if i in (2, 12) else None
                units.append(mix_au(values, (None, Direct(61), route), masks=(masks[i],),
                                    unmapped=unmapped, order=(2, 0, 1) if i % 2 else (1, 2, 0)))
            with self.subTest(unmapped=unmapped):
                self.compare(units, expected, mask=7, relative=0)
                self.compare(units, expected[12 * 512:], mask=7, preroll=12, relative=0)

    def test_returning_hra_beds(self):
        # ID 0 has a preceding Core and two XXCH sets in alternating
        # order. ID 1 carries one XXCH per AU of each split Core.
        groups = ((2, 6), (8, 5), (4, 6), (2, 5), (2, 6))
        masks = [mask for width, mask in groups for _ in range(width)]
        first = [extensions.unit(i, 7, 'none', 48000, external=True, es=False, split=True)
                 for i in range(len(masks))]
        second = hd(self.root / 'xxch-5.dts').samples * 6
        parts = []
        for width, _ in groups:
            start = len(parts)
            parts.extend(alignment_parts(second[start:start + width], width, kind=20, channels=8, mix=True))
        a, b = [frames(self.decode(source, mode='hra')[1], 8) for source in (first, second)]
        self.assertTrue(all(any(x) and any(y) and x != y for x, y in zip(zip(*a), zip(*b))))
        expected = [x if masks[i // 512] & 1 else y for i, (x, y) in enumerate(zip(a, b))]
        units = []
        for i, ((base, xxch), stem, mask) in enumerate(zip(map(split, first), parts, masks)):
            main = asset(base, kind=5, static=False, extra=xxch)
            layer = mix_au((main, stem, self.cores[i % 3]), (None, None, Direct(0, secondary=False)),
                           channels=(8, 8, 2), layouts=(0x84b,), order=(2, 0, 1) if i % 2 else (1, 2, 0),
                           masks=(mask,))
            units.append(base + layer)
        report = self.compare(units, expected, mask=7, last_primary=1, relative=0)
        self.assertEqual(report['speakers'], ['FL', 'FR', 'FC', 'LFE', 'Lss', 'Rss', 'Lsr', 'Rsr'])
        self.compare(units, expected[16 * 512:], mask=6, preroll=16, relative=0)

        # The same XXCH can travel inside the leading Core. The ExSS
        # descriptor then names both components without a second payload.
        def in_core(components):
            result = []
            descriptor = (bits((4, 0), (12, components)), bytes(4))
            for i, ((base, xxch), stem, mask) in enumerate(zip(map(split, first), parts, masks)):
                layer = mix_au((descriptor, stem, self.cores[i % 3]), (None, None, Direct(0, secondary=False)),
                               channels=(8, 8, 2), layouts=(0x84b,), masks=(mask,))
                result.append(extensions.embed_xxch(base, xxch) + layer)
            return result

        self.compare(in_core(3), expected, mask=7, last_primary=1, relative=0)
        self.decode(in_core(1), '--presentation', '0', reject=True)

    def test_returning_core_extensions(self):
        # The leading Core carries either XCh or X96. The alternate
        # primary has the same roles at 48 kHz, with BC in an XXCH set
        # for the 6.1 programme. Only its audible run enters the FIR.
        masks = (5, 6, 6, 5, 5)
        bases = [extensions.unit(i + 1, 5, 'none', 48000, external=True, es=False) for i in range(len(masks))]
        for count, layer, mode, components, layout in ((6, 'none', 'es', 9, 0x1f), (5, 'x96', '96-24', 5, 15)):
            main = [extensions.unit(i, count, layer, 48000, external=False, es=True) for i in range(len(masks))]
            if mode == 'es':
                stems, reference = [], []
                head = bits((3, 0), (1, 1), (1, 0)) + extensions.coding(1)
                for i, core in enumerate(bases):
                    group = extensions.set_header(head) + extensions.byte_pack(extensions.low((5,), i + 1))
                    rear = extensions.xxch_frame([group], 7, 0x3f)
                    rear += bytes(-len(rear) % 4)
                    stems.append(asset(core, kind=20, static=False, extra=rear))
                    reference.append(extensions.embed_xxch(core, rear))
                alt = frames(self.decode(reference, mode='hra')[1], 7)[512:1536]
                rate, ticks, lookahead = 48000, 512, 0
            else:
                stems = bases
                alt = resample(self.source(bases)[512:1536], 48000, 96000)
                rate, ticks, lookahead = 96000, 1024, 80
            info, data = self.decode(main, mode=mode)
            expected = list(frames(data, count + 1))
            expected[ticks:3 * ticks] = alt
            descriptor = (bits((4, 0), (12, components)), bytes(4))
            for order in ((2, 1), (1, 0, 2)):
                with self.subTest(mode=mode, order=order):
                    units = [a + mix_au((descriptor, b, c), (None, None, Direct(0, secondary=False)),
                                        channels=(count + 1, count + 1, 2), rates=(rate, 48000, 48000),
                                        layouts=(layout,), masks=(mask,), order=order)
                             for a, b, c, mask in zip(main, stems, self.cores * 2, masks)]
                    report = self.compare(units, expected, mask=7, ticks=ticks, rate=rate,
                                          lookahead=lookahead, relative=1e-6 if lookahead else 0)
                    self.assertEqual(report['speakers'], info['speakers'])
                    self.compare(units, expected[3 * ticks:], mask=5, preroll=3, ticks=ticks,
                                 rate=rate, lookahead=lookahead, relative=0)

    def test_returning_hra_control_and_history(self):
        source = hd(self.root / 'xxch-5.dts').samples * 2
        parts = alignment_parts(source, 2, kind=20, channels=8, mix=True)
        # Table 7-10 orders the rear pair before the side pair.
        silent = ((0, 0),) * 2
        rear = Matrix(0, silent * 2 + IDENTITY + silent)
        side = Matrix(0, silent * 3 + IDENTITY[::-1])

        def programme(*, damage=False, omit=False, changed=False, jump=6, send=side):
            result = []
            for i, (core, aux, part) in enumerate(zip(self.cores * 2, self.alt * 2, parts)):
                if i == 2 and damage:
                    # The four-byte Core sync precedes the XXCH header.
                    nav, body = part
                    part = nav, body[:12] + bytes([body[12] ^ 1]) + body[13:]
                control = rear if i == 0 else send if i == 4 else None
                layer = mix_au((core, aux, part), (None, Direct(0, secondary=False), control),
                               channels=(2, 2, 8), order=(0, 1) if omit and i == 3 else (2, 0, 1),
                               masks=(3 if i in (2, 3) else 7,), pcm_bits=(24, 24, 16 if changed and i == 3 else 24))
                result.append(with_timecode(layer, (i + (i >= jump)) * 512))
            return result

        hra = frames(self.decode(source, mode='hra')[1], 8)
        bed = self.source(self.cores * 2)
        expected = [x[6:] for x in hra[:1024]] + list(bed[1024:2048]) + [(x[5], x[4]) for x in hra[2048:]]
        self.compare(programme(), expected, mask=7, relative=0)
        self.compare(programme(), expected[2048:], mask=7, preroll=4, relative=0)
        for issue in (dict(damage=True), dict(omit=True), dict(changed=True), dict(send=None),
                      dict(jump=3), dict(jump=5)):
            with self.subTest(issue=issue):
                units = programme(**issue)
                self.compare(units[:4], expected[:2048], mask=7, relative=0)
                for skip in (0, 4):
                    self.decode(units, '--presentation', '0', '--preroll', str(skip), reject=True)

    def test_late_split_hra(self):
        # ID 2 starts just after a clock discontinuity. Its first AU
        # contains only a Core sync and XXCH. HFLAG arrives one AU later.
        source = (hd(self.root / 'xxch-5.dts').samples * 2)[:4]
        parts = alignment_parts(source, 2, kind=20, channels=8, mix=True)
        expected = [x[6:] for x in frames(self.decode(source, mode='hra')[1], 8)]
        a, b, _ = self.cores
        rear = Matrix(0, ((0, 0),) * 4 + IDENTITY + ((0, 0),) * 2)
        controls = (None, Direct(0, secondary=False), rear)
        start = with_timecode(mix_au((a, b), controls[:2], masks=(3,)), 0)
        for inactive in (0, 2):
            units = [start]
            for i, part in enumerate(parts):
                layer = mix_au((a, b, part), controls, channels=(2, 2, 8), masks=(3 if i < inactive else 7,))
                units.append(with_timecode(layer, (i + 2) * 512))
            self.compare(units, expected[512 * inactive:], mask=7, preroll=1 + inactive, relative=0)
            nav, body = parts[1]
            pred = nav, body[:6] + bytes([body[6] | 1]) + body[7:]
            layer = mix_au((a, b, pred), controls, channels=(2, 2, 8), masks=(3 if inactive else 7,))
            units[2] = with_timecode(layer, 1536)
            self.decode(units, '--presentation', '0', '--preroll', str(1 + inactive), reject=True)

    def test_new_core_clock_origin(self):
        a, b, c = self.cores
        control = Direct(0, secondary=False)
        start = with_timecode(mix_au((a, b), (None, control), masks=(3,)), 0)

        def sequence(first):
            return [start] + [with_timecode(mix_au((a, b, stem), (None, control, Direct(0)),
                                                   masks=(mask,)), stamp)
                              for stem, mask, stamp in ((first, 3, 1024), (b, 7, 1536))]

        # The initial jump precedes the new Core. HFLAG still determines
        # whether it can begin with empty prediction history.
        self.compare(sequence(c), self.source((c, b))[512:], mask=7, preroll=2, relative=0)
        pred = bytearray(c)
        pred[10] |= 1
        self.decode(sequence(pred), '--presentation', '0', reject=True)

    def test_core_discontinuity(self):
        a, b, c = self.cores
        controls = (None, Direct(61), Matrix(61, IDENTITY))

        def packet(stem, mask=3, **opts):
            return mix_au((a, b, stem), controls, masks=(mask,), **opts)

        active = packet(c, 7)
        bad = bytearray(c)
        bad[9] |= 16  # An invalid fixed bit inside the inactive Core.
        split = core_parts(joined_core((a, b)), 2, cuts=(4,), mix=True)
        for gap in (packet(bad), packet(c, order=(0, 1)), packet(c, unmapped=(2,)),
                    packet(split[0]), packet(split[1]), packet(c, pcm_bits=(24, 24, 16))):
            # A later complete frame cannot repair missing predictor or
            # QMF history. It remains safe to finish the other programme.
            prefix = [active, gap, packet(c)]
            self.decode(prefix, '--presentation', '0')
            self.decode([*prefix, active], '--presentation', '0', reject=True)
        # Re-entry cannot abandon the second half of a split window or
        # inherit a supplementary control from a previous active run.
        self.decode([active, packet(split[0]), active], '--presentation', '0', reject=True)
        no_send = mix_au((a, b, c), (*controls[:2], None), masks=(7,))
        self.decode([active, packet(c), no_send], '--presentation', '0', reject=True)

    def test_segment_xll_matrix_and_prefetch(self):
        # ID 2 has already received the start of its next XLL frame when
        # the directory inserts a new matrix input ahead of it.
        stereo = (self.root / 'xll-stereo.dts').read_bytes()
        delayed = xll_parts((stereo,) * 3, kind=17)
        extra = asset(b'', kind=17, static=False, extra=(self.root / 'matrix-48000.xll').read_bytes())
        route = Matrix(61, ((0, 61), (61, 0), (61, 0)))
        units = [mix_au((core, extra, part), (None, route, Direct(61) if not i else None),
                        channels=(2, 3, 2), unmapped=(1,), masks=(mask,), order=(2, 1, 0))
                 for i, (core, part, mask) in enumerate(zip(self.cores, delayed, (5, 7, 5)))]
        wave = frames(self.decode([stereo], mode='xll')[1])
        signals = self.matrix_samples(512)
        expected = []
        for i, (x, y) in enumerate(self.source(self.cores)):
            u, v = wave[i % 512] if i >= 512 else (0., 0.)
            a, b, c = signals[i % 512] if 512 <= i < 1024 else (0., 0., 0.)
            expected.append((x + b + c + u, y + a + v))
        self.check_xll(self.compare(units, expected, mask=7, relative=1e-6), 6, muted=4)

    def test_segment_preloaded_xll_matrix(self):
        # The first two AUs prime ID 0 and the still inactive matrix
        # input. Four selected sets contribute five rows in original order.
        stereo = split((self.root / 'xll-stereo.dts').read_bytes())[1]

        def stem(payload, delay=0, offset=0):
            return asset(b'', kind=17, static=False, extra=payload, delay=delay, offset=offset)

        ready = stem(stereo)
        main = [stem(stereo[:4], 2), stem(stereo[4:12], offset=None), stem(stereo[12:], offset=None)] + [ready] * 4
        sends = IDENTITY + ((61, 61), (61, 0), (0, 61))
        masks = (3, 3, 5, 5, 3, 5, 5)
        for rate in (48000, 192000):
            with self.subTest(rate=rate):
                a, b, c, d = [(self.root / f'matrix-{rate}-{v}.xll').read_bytes() for v in (0, 3, 5, 6)]
                matrix = (stem(a[:4], 2), stem(a[4:], offset=None), stem(b, 1),
                          stem(c[:4], 1), stem(c[4:] + d[:4], 1, len(c) - 4), stem(d[4:], offset=None), stem(a))
                units = []
                for i, payload in enumerate(matrix):
                    route = Matrix(0, sends if i == 2 else sends[::-1]) if i in (2, 5) else None
                    units.append(mix_au((main[i], ready, payload), (None, Direct(0, secondary=False), route),
                                        masks=(masks[i],), channels=(2, 2, 5), unmapped=(2,), rates=(48000, 48000, rate),
                                        order=(i % 3, (i + 1) % 3, (i + 2) % 3)))

                # FIR endpoints and matrix rows restart at reentry. The
                # inactive version C supplies its successor's prefix only.
                def run(groups, reverse=False):
                    samples = 512 * rate // 48000
                    rows = [row for group in groups for row in self.matrix_samples(samples, channels=group)]
                    if rate != 48000:
                        rows = resample(rows, rate, 48000)
                    if reverse:
                        rows = (row[::-1] for row in rows)
                    return [(x + both + l, y + both + r) for x, y, both, l, r in rows]

                first = (0, 1, 8, 4, 6)
                active = run((first, (2, 3, 8, 5, 6))) + self.matrix_samples(512, channels=(0, 1))
                active += run(((0, 1, 8, 5, 7), first), reverse=True)
                expected = [(0., 0.)] * 1024 + active
                report = self.compare(units, expected, mask=7, lookahead=0 if rate == 48000 else 40,
                                      relative=0 if rate == 48000 else 1e-6)
                self.check_xll(report, 7, muted=1)
                if rate == 48000:
                    # Change the actual row count or clock during the
                    # inactive interval, leaving the ExSS layout intact.
                    for name in ('matrix-48000.xll', 'matrix-192000-5.xll'):
                        wrong = (self.root / name).read_bytes()
                        gap = stem(wrong[4:] + d[:4], 1, len(wrong) - 4)
                        bad = mix_au((ready, ready, gap), (None, Direct(0, secondary=False), None),
                                     masks=(3,), channels=(2, 2, 5), unmapped=(2,))
                        prefix = units[:4] + [bad]
                        self.compare(prefix, expected[:5 * 512], mask=7, relative=0)
                        self.decode(prefix + units[5:], '--presentation', '0', reject=True)
                if args.cli:
                    source = self.root / 'standalone.dts'
                    source.write_bytes(b''.join(units))
                    _, decoded = self.decode(units, '--presentation', '0', '--preroll', '2')
                    opts = ('--dts-native-mix', '--presentation', '0', '--dts-start-at-xll')
                    self.check_xll_ranges(source, opts, decoded, 3 * 512)

    def test_segment_resampled_xll(self):
        # The same XLL returns with a different matrix. Each active run
        # has its own FIR endpoints and initial gain. The two Core assets
        # retain their synthesis history throughout, even across reordering.
        high = self.high_units() * 2
        parts = xll_parts(high, kind=17, buffered=False)
        masks = (5, 7, 7, 5, 7, 5)
        units = []
        for i, (a, b, c) in enumerate(zip(self.cores * 2, parts, self.alt * 2)):
            route = Matrix(61, IDENTITY[::-1] if i == 4 else IDENTITY, mode=1, limit=7)
            controls = (None, route, Matrix(61, IDENTITY, mode=1))
            units.append(mix_au((a, b, c), controls, rates=(48000, 96000, 48000), masks=(masks[i],),
                                order=(2, 0, 1) if i % 2 else (0, 1, 2), rev2=(None, (103, 139), None)))
        inputs = frames(self.decode(high, mode='xll')[1])
        send = [(0., 0.)] * 3072
        send[512:1536] = resample(inputs[1024:3072], 96000, 48000)
        send[2048:2560] = [(r, l) for l, r in resample(inputs[4096:5120], 96000, 48000)]
        expected = [tuple(x + y + z * drc_gain(-6 if i % 512 < 256 else 3) for x, y, z in zip(a, b, c))
                    for i, (a, b, c) in enumerate(zip(self.source(self.cores * 2), self.source(self.alt * 2), send))]
        report = self.compare(units, expected, mask=7, lookahead=40, relative=1e-6)
        self.check_xll(report, 2)
        self.check_drc(report, 2, rev2=2)
        self.compare(units, expected[2560:], mask=5, preroll=5, relative=1e-6)
        if args.cli:
            src = self.root / 'segments.dts'
            src.write_bytes(b''.join(units))
            opts = ('--dts-native-mix', '--presentation', '0')
            _, reference = self.decode(units, '--presentation', '0')
            self.check_xll_ranges(src, opts, reference, 1536)

    def test_segment_implicit_xll_layout(self):
        # Both beds have eight inputs and omit their ExSS speaker mask.
        # The same matrix is valid for each separately. Only the XLL
        # channel sets distinguish a rear pair from a front height pair.
        beds = [xll_parts(standalone(self.root / name, 8).samples[:1], kind=17, buffered=False)[0]
                for name in ('xll-switch.dts', 'xll-top-front.dts')]
        controls = (None, Direct(61), Matrix(0, IDENTITY * 4))

        def unit(i, bed):
            return mix_au((self.cores[i], self.alt[i], bed), controls, channels=(2, 2, 8),
                          implicit_masks=(2,), masks=(3 if i == 1 else 7,))

        routed = [(sum(row[::2]), sum(row[1::2])) for row in self.matrix_samples(512, channels=range(8))]
        middle = [(x + u, y + v) for (x, y), (u, v)
                  in zip(self.source(self.cores)[512:1024], self.source(self.alt)[512:1024])]
        for first, other in permutations(beds):
            start = [unit(0, first), unit(1, first)]
            self.compare(start + [unit(2, first)], routed + middle + routed, mask=7, relative=0)
            for skip in (0, 2):
                self.decode(start + [unit(2, other)], '--presentation', '0', '--preroll', str(skip), reject=True)

            def partial(data, offset=None, delay=0):
                return asset(b'', kind=17, static=False, extra=data, offset=offset, delay=delay)

            # Without an ExSS speaker mask, a prefetched bed still has
            # to keep the declared roles of every due XLL frame.
            signal = first[1]
            for gap in (signal, other[1]):
                prefix = [unit(0, partial(signal + gap[:4], 0)),
                          unit(1, partial(gap[4:] + signal[:4], len(gap) - 4, 1))]
                resumed = prefix + [unit(2, partial(signal[4:]))]
                if gap == signal:
                    self.compare(resumed, routed + middle + routed, mask=7, relative=0)
                else:
                    self.decode(resumed, '--presentation', '0', reject=True)
                # An explicit complete local frame is independent of
                # any previous prefix, even after the gap changed roles.
                self.compare(prefix + [unit(2, first)], routed + middle + routed, mask=7, relative=0)

    def test_implicit_primary_history(self):
        # A front Core owns ID 0 even when the ExSS omits its descriptor.
        # It cannot return as a fresh embedded Core with lost QMF history.
        a, _, c = self.cores
        data = split((self.root / 'xll-stereo.dts').read_bytes())[1]
        lossless = asset(b'', kind=17, static=False, extra=data)
        controls = (None, None, Direct(61))

        def packet(first, mask, order):
            return mix_au((first, lossless, lossless), controls, order=order, masks=(mask,))

        middle = packet(a, 6, (1, 2))
        last = packet(c, 5, (0, 1, 2))
        self.decode([middle, last], '--presentation', '0')  # Truly new ID.
        prefix = (bits((2, 0), (2, 0), (12, 1)), bytes(4))
        for order in ((1, 2), (0, 1, 2)):
            first = a + packet(prefix, 5, order)
            with self.subTest(order=order):
                self.decode([first, middle], '--presentation', '0')
                self.decode([first, middle, last], '--presentation', '0', reject=True)

                # A second programme references this same preceding Core
                # while the selected programme leaves ID 0 inactive.
                other = a + mix_au((prefix, lossless, lossless), controls, order=order, masks=(6, 5))
                rejoin = mix_au((c, lossless, lossless), controls, masks=(5, 6))
                self.decode([other], '--presentation', '0')
                self.decode([other, rejoin], '--presentation', '0', reject=True)

    def test_preceding_core_return(self):
        # An explicit reference and an omitted descriptor can name the
        # same leading Core. Its history stays separate from the second
        # primary, whose own embedded Core remains present throughout.
        descriptor = (bits((4, 0), (12, 1)), bytes(4))
        masks = (5, 6, 6, 5, 6, 5)
        a, b = self.cores * 2, self.alt * 2
        wanted = [x if masks[i // 512] & 1 else y
                  for i, (x, y) in enumerate(zip(self.source(a), self.source(b)))]
        for explicit in (False, True):
            units = []
            for i, (main, alt, mask) in enumerate(zip(a, b, masks)):
                order = (1, 2, 0) if bool(i % 2) == explicit else (2, 1)
                units.append(main + mix_au((descriptor, alt, main), (None, None, Direct(0, secondary=False)),
                                           order=order, masks=(mask,)))
            self.compare(units, wanted, mask=7, relative=0)

    def test_primary_clock_and_speaker_continuity(self):
        # The two possible beds are valid individually but the output
        # cannot change format at a cut. Neither has its own ExSS mask.
        def part(name, n, rate=48000):
            track = standalone(self.root / name, n, rate)
            return xll_parts(track.samples[:1], kind=17, buffered=False)[0]

        stereo = part('xll-stereo.dts', 2)

        def join(a, b, *, n=2, rate=48000):
            return [mix_au((a, b, self.cores[i]), (None, None, Direct(61)),
                           channels=(n, n, 2), rates=(48000, rate, 48000),
                           layouts=(2 if n == 2 else 0x84b,), masks=(mask,), implicit_masks=(0, 1))
                    for i, mask in enumerate((5, 6))]

        surround = part('xll-switch.dts', 8)
        height = part('xll-top-front.dts', 8)
        self.decode(join(surround, surround, n=8), '--presentation', '0')
        self.decode(join(surround, height, n=8), '--presentation', '0', reject=True)

        # Only the second interval needs conversion. Its new primary must
        # honour the first bed's clock even if all of AU 0 was preroll.
        units = join(stereo, part('xll-96.dts', 2, 96000), rate=96000)
        first = frames(self.decode([(self.root / 'xll-stereo.dts').read_bytes()], mode='xll')[1])
        second = frames(self.decode(self.high_units()[:1], mode='xll')[1])
        main = list(first) + resample(second, 96000, 48000)
        expected = [(x + u, y + v) for (x, y), (u, v) in zip(main, self.source(self.cores[:2]))]
        self.compare(units, expected, mask=7, last_primary=1, lookahead=40, relative=1e-6)

    def test_promoted_split_core(self):
        # The same Core changes from a swapped send to the primary and
        # back. Both Core clocks and their FIR histories span both cuts.
        high = self.high_units() * 2
        cores = self.cores * 2
        extra = self.alt * 2
        split_core = alignment_parts(cores, 2, kind=19, mix=True)
        units = []
        for i, (bed, part, aux) in enumerate(zip(high, split_core, extra)):
            # Prefetch another XLL frame just before the bed leaves. The
            # returning bed must start at AU 4 with a fresh receive queue.
            data = split(bed)[1] + (split(high[2])[1] if i == 1 else b'')
            stem = asset(b'', kind=17, static=False, extra=data)
            if i < 2:
                control = Matrix(61, IDENTITY[::-1])
            elif i < 4:
                control = Direct((0, 61 if i == 2 else 0), secondary=False)
            else:
                control = Direct(61, secondary=False)
            units.append(mix_au((stem, part, aux), (None, control, Direct(61)),
                                masks=(6 if i in (2, 3) else 7,), rates=(96000, 48000, 48000),
                                order=(2, 1, 0) if i % 2 else (0, 1, 2)))
        expected = []
        main = frames(self.decode(high, mode='xll')[1])
        send = resample(self.source(cores), 48000, 96000)
        retained = resample(self.source(extra), 48000, 96000)
        for i, ((x, y), (l, r), (u, v)) in enumerate(zip(main, send, retained)):
            at, sample = divmod(i, 1024)
            if at < 2:
                l, r = r, l
            elif at < 4:
                x = y = l = 0
                if at == 3:
                    r *= 1 - sample / 1024
            expected.append((x + l + u, y + r + v))
        for skip in (0, 2):
            self.compare(units, expected[skip * 1024:], mask=7, preroll=skip, ticks=1024, rate=96000,
                         lookahead=80, relative=1e-6)

    def test_promoted_xll_mute(self):
        # At the cut ID 1 becomes the primary and changes XLL stream ID.
        # Silence covers the entire AU, including both FIR edges. The fade
        # is applied on the native 96 kHz clock before decimation.
        high = self.high_units()
        segments = (xll_parts(high[:1], kind=17, buffered=False) +
                    xll_parts(high[1:], kind=17, buffered=False, stream_id=1))
        stereo = (self.root / 'xll-stereo.dts').read_bytes()
        bed, = xll_parts([stereo], kind=17, buffered=False)
        units = [mix_au((bed, stem, core), (None, Direct(61, secondary=False), Direct(61)),
                        masks=(6 if i else 7,), rates=(48000, 96000, 48000))
                 for i, (stem, core) in enumerate(zip(segments, self.cores))]
        lossless = frames(self.decode(high, mode='xll')[1])
        silence = [(0., 0.)] * 512
        faded = [(l * i / 1023, r * i / 1023) for i, (l, r) in enumerate(lossless[2048:])]
        main = resample(list(lossless[:1024]) + silence * 2 + faded, 96000, 48000)
        main[512:1024] = silence
        bed = list(frames(self.decode([stereo], mode='xll')[1])) + silence * 2
        expected = [(x + l + u, y + r + v)
                    for (x, y), (l, r), (u, v) in zip(bed, main, self.source(self.cores))]
        report = self.compare(units, expected, mask=7, last_primary=1, lookahead=40, relative=1e-6)
        self.check_xll(report, 3, muted=2, faded=2)

    def test_segment_xll_exit_after_preroll(self):
        # ID 2 is still acquiring XLL at the end of the first segment.
        # At 96 kHz its interval is held by the filter when ID 2 leaves.
        stereo = (self.root / 'xll-stereo.dts').read_bytes()
        reference = [(x + u, y + v) for (x, y), (u, v) in zip(self.source(self.cores), self.source(self.alt))]
        for rate, source in ((48000, [stereo] * 3), (96000, self.high_units())):
            with self.subTest(rate=rate):
                parts = xll_parts(source, kind=17)
                units = [mix_au(inputs, (None, Direct(61), Matrix(61, IDENTITY)),
                                rates=(48000, 48000, rate), masks=(mask,))
                         for inputs, mask in zip(zip(self.cores, self.alt, parts), (7, 3, 3))]
                self.decode(units, '--presentation', '0', reject=True)
                self.check_xll(self.compare(units, reference[512:], preroll=1, relative=0), 0)

    def test_segment_requires_independent_entry(self):
        a, b, c = self.cores
        primary = mix_au((a, b), (None, Direct(61)), masks=(3,))

        def packet(part, mask=5, control=Direct(61), rate=48000):
            return mix_au((a, b, part), (None, Direct(61, secondary=False), control), masks=(mask,),
                          rates=(48000, 48000, rate))

        payload = split((self.root / 'xll-stereo.dts').read_bytes())[1]

        def xll(data=payload, **opts):
            return asset(b'', kind=17, static=False, extra=data, **opts)

        pred = bytearray(c)
        pred[10] |= 1  # HFLAG allows the previous Core's ADPCM state.
        high = xll(split(self.high_units()[0])[1])
        residual = xll(split((self.root / 'xll-residual.dts').read_bytes())[1])
        for case, *sequence in (
                ('new inactive predictor', primary, packet(pred, 3), packet(c)),
                ('predictor', primary, packet(pred)),
                ('missing controls', primary, packet(xll(), control=None)),
                ('incomplete sync', primary, packet(xll(payload[:4]))),
                ('acquisition delay', primary, packet(xll(delay=1))),
                ('empty queue', packet(xll(), 3), packet(xll(delay=1))),
                ('not due', packet(xll(payload[:4], delay=2), 3), packet(xll(payload[4:], offset=None)),
                 packet(xll())),
                ('Core residual', primary, packet(residual)),
                ('dormant clock change', packet(xll(), 3), packet(high, rate=96000)),
                ('stream switch', packet(xll(), 3), packet(xll(stream_id=4)))):
            with self.subTest(case=case):
                self.decode(sequence, '--presentation', '0', reject=True)
        # Changing the set before all Core fragments arrive would leave
        # some members with a partial prediction window.
        split_main = core_parts(joined_core((a, b)), 2, mix=True)
        broken = [mix_au((part, b, xll()), (None, Direct(61), Matrix(61, IDENTITY)), masks=(mask,))
                  for part, mask in zip(split_main, (3, 7))]
        self.decode(broken, '--presentation', '0', reject=True)

    def test_selection_and_damage(self):
        a, b, c = self.cores
        bad = bytearray(a)
        bad[9] |= 16  # Reserved Core header bit, outside the directory CRC.
        mixed = mix_au((bad, b, c), (None, None, Direct(61)), masks=(6, 1))
        self.compare((mixed,), [tuple(x + y for x, y in zip(u, v))
                                for u, v in zip(self.source([b]), self.source([c]))], mask=6)
        valid = mix_au((a, b), (None, Direct(61)))
        self.decode([valid], '--presentation', '0', mode='core', reject=True)
        self.decode([mix_au((a, b), (None, None))], '--presentation', '0', reject=True)
        packet = multiplex((asset(a), asset(b)), order=(0, 1), masks=(3,), links=(0,))
        self.decode([packet], '--presentation', '0', reject=True)
        matrix = Matrix(61, ((61, 0), (0, 61)))
        update = mix_au((a, b), (None, matrix))
        wrong_layout = mix_au((a, b), (None, None), layouts=(15,))
        secondaries = mix_au((a, b, c), (None, Direct(61), Direct(61)), masks=(7,))
        with self.subTest(case='inherited matrix after speaker change'):
            self.decode([update, wrong_layout], '--presentation', '0', reject=True)
        with self.subTest(case='multiple secondaries'):
            self.decode([secondaries], '--presentation', '0', reject=True)
        for bad_case, sample in [
                ('damaged supplementary', mix_au((a, bad), (None, Direct(61)))),
                ('changed primary', mix_au((a, b, c), (None, None, Direct(61)), masks=(6,))),
                ('external', mix_au((a, b), (None, Matrix(61, matrix.rows, external=True)))),
                ('gain', mix_au((a, b), (None, Direct(62)))),
                ('matrix', mix_au((a, b), (None, Matrix(61, ((61, 0), (0, 63)))))),
                ('post', mix_au((a, b), (None, Matrix(61, matrix.rows, post=61))))]:
            with self.subTest(case=bad_case):
                self.decode([valid, sample], '--presentation', '0', reject=True)

    def test_external_primary_isolation(self):
        a, b, _ = self.cores
        mixed = mix_au((a, b), (None, Direct(61)), order=(1,), masks=(3,))
        self.decode([a + mixed], mode='core', reject=True)
        # Damage the inner sync of the sole physical asset, beyond the
        # directory CRC. Programme 1 accesses the separate Core only.
        damaged = bytearray(mix_au((a, b), (None, Direct(61)), order=(1,), masks=(3, 1)))
        damaged[-len(b)] ^= 1
        self.decode([a + damaged], '--presentation', '0', reject=True)
        _, selected = self.decode([a + damaged], '--presentation', '1', mode='core')
        self.assertEqual(selected, self.decode([a], mode='core')[1])

    def test_compatible_transport(self):
        # A compressed receiver gets the declared Core of each programme.
        # PCM gain changes affect neither selected payload.
        src = self.root / 'paired.dts'
        src.write_bytes(b''.join(a + mix_au((a, b), (None, Direct(0)), order=(1,),
                                            masks=(3, 3), links=(0, 1))
                                 for a, b in zip(self.cores, self.alt)))
        for index, units in enumerate((self.cores, self.alt)):
            ref = self.root / f'core-{index}.dts'
            ref.write_bytes(b''.join(units))
            expected, actual = ref.with_suffix('.iec'), ref.with_suffix('.selected')
            subprocess.run([args.streams, 'pack', 'dts', ref, expected], check=True, capture_output=True)
            subprocess.run([args.streams, 'pack', 'dts-compatible', src, actual, '--presentation', str(index)],
                           check=True, capture_output=True)
            self.assertEqual(actual.read_bytes(), expected.read_bytes())

    def check_track(self, src, index, want, rate=48000, mask=3, percent=None):
        option = '--dts-native-mix'
        row = rows(subprocess.check_output([args.cli, 'tracks', src], text=True))[index]
        self.assertTrue(row['codec_supported'] and row['dts_presentation_required'], row)
        first = row['dts_presentations'][0]
        self.assertTrue(first['codec_supported'], first)
        self.assertEqual((first['asset_index'], first['asset_mask'], first['dts_profile_option'],
                          first['sample_rate'], first['channels']),
                         ((mask & -mask).bit_length() - 1, mask, option, rate, 2))
        opts = ('--stream', str(index), option, '--presentation', '0')
        if percent is not None:
            opts += ('--dts-mix-drc', str(percent))
        report = rows(subprocess.check_output([args.cli, 'inspect', src, *opts], text=True))
        decoded = [r for r in report if r['type'] == 'frame']
        self.assertEqual([r['exss_asset_mask'] for r in decoded], [mask] * 3)
        if percent is not None:
            for frame in decoded:
                self.check_drc(frame, 3, percent=percent)
        dst, cuts = self.root / 'mixed.wav', self.root / 'reads.txt'
        cmd = [args.cli, 'render', src, *opts, '--target', '2.0', '--overwrite', '-o', dst]
        subprocess.run(cmd, check=True, stdout=subprocess.DEVNULL)
        self.assertTrue(frames(wav_payload(dst)) == frames(want), 'unexpected mixed PCM after time edits')
        factor = rate // 48000
        reads = ((1040 * factor, 81), (477 * factor, 209 * factor), (0, 17), (477 * factor, 209 * factor))
        cuts.write_text(''.join(f'{a} {n}\n' for a, n in reads), encoding='ascii')
        subprocess.run([*cmd, '--ranges', cuts, '--interval', str(512 * factor)], check=True, stdout=subprocess.DEVNULL)
        self.assertTrue(frames(wav_payload(dst)) == frames(b''.join(clip(want, a, a + n, 2) for a, n in reads)),
                        'mixed PCM differs from the requested ranges')

    def test_containers(self):
        if not args.cli:
            self.skipTest('requires file CLI')
        edits = ((35, 660), (982, 534))
        for kind in ('mkv', 'mp4', 'fragmented', 'separate', 'described'):
            with self.subTest(kind=kind):
                external = kind in ('separate', 'described')
                units = direct_mix(self.cores, external, kind == 'described')
                _, pcm = self.decode(units, '--presentation', '0')
                if kind == 'mkv':
                    data = matroska_tracks([mkv_entry(2)], [(1, 0, units, 5_000_000, 'ebml', 32)])
                    index, windows = 0, [(0, 1296)]
                else:
                    flags = (1 << 25 | 2 << 18 | 192 << 4) if external else (19 << 25 | 31 << 18)
                    ddts = pack('>IIIBIHB', 48000, 0, 0, 24, flags, 2, 0x80)
                    track = Track(units, 512, 48000, ddts, 48000, edits, fourcc=b'dtsh')
                    data, _ = movie(pcm_track(), track, movie_clock=48000, fragmented=kind == 'fragmented',
                                    fragment_size=2)
                    index, windows = 1, [(a, a + n) for a, n in edits]
                src = self.root / ('mix.mkv' if kind == 'mkv' else 'mix.mp4')
                src.write_bytes(data)
                want = b''.join(clip(pcm, a, b, 2) for a, b in windows)
                self.check_track(src, index, want)

    def test_drc_containers(self):
        if not args.cli:
            self.skipTest('requires file CLI')
        units = drc_mix(self.cores)
        percent = 37
        _, pcm = self.decode(units, '--presentation', '0', '--mix-drc', str(percent))
        mkv = self.root / 'drc.mkv'
        mkv.write_bytes(matroska_tracks([mkv_entry(2)], [(1, 0, units, 5_000_000, 'ebml', 32)]))
        self.check_track(mkv, 0, clip(pcm, 0, 1296, 2), percent=percent)
        edits = ((35, 660), (982, 534))
        ddts = pack('>IIIBIHB', 48000, 0, 0, 24, 19 << 25 | 31 << 18, 2, 0x80)
        track = Track(units, 512, 48000, ddts, 48000, edits, fourcc=b'dtsh')
        mp4 = self.root / 'drc.mp4'
        mp4.write_bytes(movie(track, movie_clock=48000, fragmented=True, fragment_size=2)[0])
        self.check_track(mp4, 0, b''.join(clip(pcm, a, a + n, 2) for a, n in edits), percent=percent)

    def test_high_rate_movie(self):
        if not args.cli:
            self.skipTest('requires file CLI')
        # The first, inactive asset governs ddts. The selected assets
        # have a faster PCM clock, including at cuts and seek boundaries.
        edits = ((35, 660), (982, 534))
        ddts = pack('>IIIBIHB', 48000, 0, 0, 24, 19 << 25 | 31 << 18, 2, 0x80)
        for rate in (96000, 192000):
            with self.subTest(rate=rate):
                ma = hd(self.root / f'ma-{rate}.dts').samples
                _, pcm = self.decode(ma, mode='xll-core')
                units = []
                for primary, (base, xll) in zip(self.cores, map(split, ma)):
                    lossless = asset(base, kind=21, static=False, extra=xll)
                    units.append(mix_au((primary, lossless, lossless), (None, None, Direct(0)),
                                        masks=(6, 1), rates=(48000, rate, rate)))
                track = Track(tuple(units), 512, 48000, ddts, 48000, edits, fourcc=b'dtsh')
                src = self.root / 'high.mp4'
                src.write_bytes(movie(track, movie_clock=48000, fragmented=rate == 192000, fragment_size=2)[0])
                factor = rate // 48000
                want = b''.join(clip(pcm, a * factor, (a + n) * factor, 2) for a, n in edits)
                self.check_track(src, 0, want, rate, mask=6)

    def check_xll_ranges(self, src, opts, expected, boundary):
        dst, cuts = self.root / 'lossless.wav', self.root / 'intervals.txt'
        cmd = [args.cli, 'render', src, *opts, '--target', '2.0', '--overwrite', '-o', dst]
        subprocess.run(cmd, check=True, stdout=subprocess.DEVNULL)
        self.assertTrue(frames(wav_payload(dst)) == frames(expected), 'wrong output across XLL acquisition')
        # Jump back through the acquisition or edit boundary, then repeat.
        reads = ((len(expected) // 8 - 23, 23), (boundary - 9, 51), (0, 11), (boundary - 9, 51))
        cuts.write_text(''.join(f'{a} {n}\n' for a, n in reads), encoding='ascii')
        subprocess.run([*cmd, '--ranges', cuts, '--interval', '256'], check=True, stdout=subprocess.DEVNULL)
        want = b''.join(clip(expected, a, a + n, 2) for a, n in reads)
        self.assertTrue(frames(wav_payload(dst)) == frames(want), 'wrong mixed PCM after seek')

    def test_mixed_xll_matroska(self):
        if not args.cli:
            self.skipTest('requires file CLI')
        ma = hd(self.root / 'ma-stereo.dts').samples[:3]
        _, full = self.decode(ma, mode='xll-core')
        _, core = self.decode([split(ma[0])[0]], mode='core')
        standalone = ((self.root / 'xll-stereo.dts').read_bytes(),) * 3
        _, independent = self.decode(standalone, mode='xll')
        parts = xll_parts(standalone, kind=17)
        commentary = tuple(mix_au(pair, (None, Direct(61))) for pair in zip(self.cores, parts))
        _, primary = self.decode(self.cores, mode='core')
        opts = ('--dts-native-mix', '--presentation', '0')
        src = self.root / 'delayed.mkv'
        # The first two AUs share one packet. Only the waiting contribution
        # falls back to Core or silence. The other asset plays from sample 0.
        for units, main, extra, mask, fallback, muted in (
                (delayed_mix(ma), full, core + full[4096:], 3, 1, 0),
                (commentary, primary, bytes(4096) + independent[4096:], 2, 0, 2)):
            with self.subTest(xll_mask=mask):
                lace = (units[0] + units[1], units[2])
                src.write_bytes(matroska_tracks([mkv_entry(2)], [(1, 0, lace, 5_000_000, 'ebml', 32)]))
                row, = rows(subprocess.check_output([args.cli, 'tracks', src], text=True))
                mix = row['dts_presentations'][0]
                self.assertTrue(mix['codec_supported'], mix)
                self.assertEqual(mix['probe'], 'first_lossless_access_unit', mix)
                self.assertNotIn('dts_start_option', mix)
                report = rows(subprocess.check_output([args.cli, 'inspect', src, *opts], text=True))
                decoded = [r for r in report if r['type'] == 'frame']
                self.assertEqual([f['start_sample'] for f in decoded], [0, 512, 1024])
                self.assertEqual([f['compatibility_fallback'] for f in decoded], [bool(fallback), False, False])
                for i, frame in enumerate(decoded):
                    self.assertTrue(frame['base_decoded'])
                    self.assertEqual(frame['exss_xll'], dict(asset_mask=mask, core_mask=0 if i else fallback,
                                                            muted_mask=0 if i else muted, fade_in_mask=0))
                pcm = b''.join(pack('<ff', x + l, y + r) for (x, y), (l, r) in zip(frames(main), frames(extra)))
                self.check_xll_ranges(src, opts, clip(pcm, 0, 1296, 2), 512)
                self.check_xll_ranges(src, (*opts, '--dts-start-at-xll'), clip(pcm, 512, 1296, 2), 512)

    def test_mixed_xll_programme_boundaries(self):
        if not args.cli:
            self.skipTest('requires file CLI')
        ma = hd(self.root / 'ma-stereo.dts').samples[:3]
        opts = ('--dts-native-mix', '--presentation', '0')
        # Only programme 2 (the immediate MA asset alone) has a full frame.
        prefix = self.root / 'prefix.mkv'
        prefix.write_bytes(matroska_tracks([mkv_entry(2)], [(1, 0, delayed_mix(ma)[0], 0)]))
        row, = rows(subprocess.check_output([args.cli, 'tracks', prefix], text=True))
        self.assertEqual([p['codec_supported'] for p in row['dts_presentations']], [False, False, True])
        # Table 5-4 AMODE 10 has no supported Core layout. Only programme 1
        # requires that asset's compatible audio while its XLL is buffered.
        first = bytearray(ma[0])
        first[7] |= 2  # AMODE 2 -> 10
        delayed = xll_parts((bytes(first), *ma[1:]))
        units = tuple(mix_au(parts, (None, Direct(61), Direct(61)), masks=(3, 5))
                      for parts in zip(self.cores, self.alt, delayed))
        src = self.root / 'arrangement.mkv'
        src.write_bytes(matroska_tracks([mkv_entry(2)], [(1, 0, units, 0, 'ebml', 32)]))
        row, = rows(subprocess.check_output([args.cli, 'tracks', src], text=True))
        normal, unsupported = row['dts_presentations']
        self.assertTrue(normal['codec_supported'], normal)
        self.assertFalse(unsupported['codec_supported'], unsupported)
        self.assertEqual(unsupported['diagnostic']['message'], 'unsupported_dts_core_arrangement')
        # A delayed inactive asset must never move the selected Core mix's origin.
        src = self.root / 'inactive.dts'
        src.write_bytes(b''.join(units))
        report = rows(subprocess.check_output([args.cli, 'inspect', src, *opts], text=True))
        self.assertEqual([r['start_sample'] for r in report if r['type'] == 'frame'], [0, 512, 1024])
        result = subprocess.run([args.cli, 'inspect', src, *opts, '--dts-start-at-xll'], capture_output=True)
        self.assertEqual(result.returncode, 1, result.stderr)

    def test_replacement_during_xll_acquisition(self):
        if not args.cli:
            self.skipTest('requires file CLI')
        primary = (self.root / 'xll-stereo.dts').read_bytes()
        stem, ready = xll_parts((primary, primary), kind=17, buffered=False)
        waiting, acquired = xll_parts((primary, primary), kind=17)
        controls = (None, Direct(61, secondary=False), Direct(61))

        def packet(low, middle, mask):
            return mix_au((low, middle, ready), controls, masks=(mask,))

        # Only ID 1 is waiting. ID 0 exits as it becomes audible. The
        # catalogue probe must retire its earlier acquisition as well.
        units = [packet(stem, waiting, 7), packet(stem, acquired, 6)]
        src = self.root / 'acquisition.mkv'
        src.write_bytes(matroska_tracks([mkv_entry(2)], [(1, 0, units, 0, 'ebml', 21)]))
        row, = rows(subprocess.check_output([args.cli, 'tracks', src], text=True))
        programme, = row['dts_presentations']
        with self.subTest(case='retired asset'):
            self.assertTrue(programme['codec_supported'], programme)
            self.assertEqual(programme['probe'], 'first_lossless_access_unit')

        # A partial prefetch on the outgoing ID 0 must be discarded
        # when the same ID returns with a complete independent frame.
        a, b, _, c = (split(unit)[1] for unit in hd(self.root / 'ma-stereo.dts', repeat=2).samples[:4])

        def xll(data, **kw):
            return asset(b'', kind=17, static=False, extra=data, **kw)

        units = [packet(xll(a + b[:4]), xll(b[:4], delay=2), 7),
                 packet(stem, xll(b[4:12], offset=None), 6),
                 packet(xll(c), xll(b[12:], offset=None), 7)]
        _, expected = self.decode(units, '--presentation', '0', '--preroll', '2')
        src = self.root / 'reentry.dts'
        src.write_bytes(b''.join(units))
        target = self.root / 'reentry.wav'
        opts = ('--dts-native-mix', '--presentation', '0', '--dts-start-at-xll')
        subprocess.run([args.cli, 'render', src, *opts, '--target', '2.0', '-o', target],
                       check=True, stdout=subprocess.DEVNULL)
        self.assertEqual(wav_payload(target), expected)

    def test_mixed_xll_movie_edits(self):
        if not args.cli:
            self.skipTest('requires file CLI')
        src = self.root / 'delayed.mp4'
        start = '--dts-start-at-xll'
        for rate, shift in ((96000, 1), (192000, 2)):
            ma = hd(self.root / f'ma-{rate}.dts').samples
            _, full = self.decode(ma, mode='xll-core')
            reference = b''.join(pack('<ff', 2 * x, 2 * y) for x, y in frames(full))
            # Asset 0 is immediately available. Asset 1 needs AU 0 to
            # prime both its XLL buffer and its Core residual filter.
            pairs = zip(xll_parts(ma, buffered=False), xll_parts(ma))
            units = tuple(mix_au(pair, (None, Direct(61)), rates=(rate, rate),
                                 order=(i % 2, 1 - i % 2)) for i, pair in enumerate(pairs))
            raw = self.root / 'delayed.dts'
            raw.write_bytes(b''.join(units))
            self.check_xll_ranges(raw, ('--dts-native-mix', '--presentation', '0', start),
                                  clip(reference, 512 << shift, 1536 << shift, 2), 512 << shift)
            ddts = pack('>IIIBIHB', rate, 0, 0, 24, shift << 30 | 21 << 25 | 31 << 18, 2, 0x80)
            for begin, fragmented in ((511, False), (544, True)):
                with self.subTest(rate=rate, begin=begin):
                    edits = ((begin, 400), (1040, 464))
                    track = Track(units, 512, rate, ddts, 48000, edits, fourcc=b'dtsh')
                    data, positions = movie(pcm_track(), track, movie_clock=48000,
                                            fragmented=fragmented, fragment_size=1)
                    src.write_bytes(data)
                    row = rows(subprocess.check_output([args.cli, 'tracks', src], text=True))[1]
                    mix = row['dts_presentations'][0]
                    self.assertTrue(mix['codec_supported'], mix)
                    self.assertEqual((mix['probe'], mix['sample_rate'], mix.get('dts_start_option')),
                                     ('first_lossless_access_unit', rate, start if begin < 512 else None), mix)
                    opts = ('--stream', '1', '--dts-native-mix', '--presentation', '0')
                    if begin < 512:
                        rejected = subprocess.run([args.cli, 'inspect', src, *opts], capture_output=True)
                        self.assertEqual(rejected.returncode, 1, rejected.stderr)
                        opts += (start,)
                    header, first, second, end = rows(subprocess.check_output([args.cli, 'inspect', src, *opts],
                                                                             text=True))
                    for item in (mix, header):
                        self.assertEqual((item['xll_preroll_aus'], item['xll_preroll_samples']), (1, 512 << shift))
                    self.assertEqual([f['source_byte'] for f in (first, second)], positions[1][1:])
                    self.assertEqual([(f['au'], f['start_sample']) for f in (first, second)],
                                     [(1, 512 << shift), (2, 1024 << shift)])
                    self.assertEqual(end['frames'], 2)
                    spans = [clip(reference, max(a, 512) << shift, (a + n) << shift, 2) for a, n in edits]
                    self.check_xll_ranges(src, opts, b''.join(spans), len(spans[0]) // 8)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('streams', type=Path)
    parser.add_argument('fixture', type=Path)
    parser.add_argument('--cli', type=Path)
    args, tests = parser.parse_known_args()
    unittest.main(argv=[__file__, *tests])
