# SPDX-License-Identifier: Apache-2.0
"""Self-authored DTS Express access units and decoder checks (TS 102 114 §§7, 9)."""
import argparse
from array import array
from binascii import crc_hqx
import hashlib
import json
import math
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

from fixtures.dts_lbr_downmix import coefficients, stereo_pairs
from fixtures.dts_lbr_residual import chunk, le, residual_chunks


def extension_header(groups=15, sample_code=12, depth=24, static=True, sync=True, flags=0x14,
                     *, component_bytes=4060, sync_distance=1):
    # One ExSS 0 asset, coding mode 2. Duration is in reference clock cycles.
    clock = 0 if sample_code <= 2 else 1 if sample_code <= 6 else 2
    if flags & 0x1c in (4, 12):
        clock = 0  # 4096 ticks at 32 kHz = 6144 output samples at 48 kHz.
    # Table 7-10 speaker groups. A mask occupies whole four-bit fields.
    width = 4 * ((groups.bit_length() + 3) // 4)
    channels = sum(2 if 0xae66 & (1 << bit) else 1 for bit in range(width) if groups & (1 << bit))
    fields = [(32, 0x64582025), (11, 0), (8, 35), (16, 36 + component_bytes - 1), (1, int(static))]
    if static:
        fields += [(2, clock), (3, 7), (7, 0), (1, 1), (8, 1), (1, 0)]
    fields += [(16, component_bytes - 1), (9, 15), (3, 0)]
    if static:
        fields += [(3, 0), (5, depth - 1), (4, sample_code), (8, channels - 1), (1, 1)]
        if channels > 2:
            fields += [(1, 0)]
        if channels > 6:
            fields += [(1, int(bool(flags & 0x40)))]
        fields += [(1, 1), (2, width // 4 - 1), (width, groups), (3, 0)]
    fields += [(2, 0), (2, 2), (14, component_bytes - 1), (1, int(sync))]
    if sync:
        fields.append((2, (1, 2, 4, 8).index(sync_distance)))
    bits = ''.join(f'{value:0{width}b}' for width, value in fields)
    header = int(bits.ljust(34 * 8, '0'), 2).to_bytes(34, 'big')
    return header + struct.pack('>H', crc_hqx(header[5:], 0xffff))


def wrap(payload, *, groups=15, sample_code=12, depth=24, bitrate=384000,
         init=2, static=True, checksum=True, flags=0x14, scaled=None, component_bytes=4060, sync_distance=1):
    config = struct.pack('>IB', 0x0a801921, init) if init else b''
    if init == 2:
        flags |= int(depth == 24) | (2 if groups & 8 else 0)
        scaled = bitrate if scaled is None else scaled
        high = (bitrate >> 16) | ((scaled >> 16) << 4)
        config += struct.pack('<BHHBBHH', sample_code, groups, 0x0801, flags, high,
                              bitrate & 65535, scaled & 65535)
    size = component_bytes - len(config) - 3
    header = struct.pack('>BH', 0x84 if checksum else 0x86, size)
    fill = size - (2 if checksum else 0) - len(payload) - 3
    data = payload + struct.pack('>BH', 0x80, fill) + bytes(fill)
    if checksum:
        data = struct.pack('>H', (sum(header) + sum(data)) & 0xffff) + data
    exss = extension_header(groups, sample_code, depth, static, bool(init), flags,
                            component_bytes=component_bytes, sync_distance=sync_distance)
    return exss + config + header + data


def tonal(channels, *, leaders=None, first_step=None):
    # §9.6.2.3. Successive frequency steps of 64, each routed to one channel.
    width = (channels - 1).bit_length()
    step = '010001' + le(5, 4)
    tones = ''.join((first_step if first_step and not n else step) +
                    (le(i, width) if width else '') + '0' * (5 + channels)
                    for n, i in enumerate(range(channels) if leaders is None else leaders))
    return chunk(14, le(37, 6) * 6) + chunk(21, tones + '011010')


def subwoofer(count=64):
    # Table 9-53. Eight positive and eight negative deltas at 750 Hz.
    lfe = le(0x800000 + 1000000, 24) + le(95, 8)
    for i in range(count):
        lfe += le((15 if i % 2 else 16) + (32 if i % 16 >= 8 else 0), 6)
    return chunk(10, lfe)


def content():
    return subwoofer() + tonal(5)


def access_unit():
    return wrap(content())


def bitrate_units(*, repeat_headers=False):
    # Table 9-20. For five full-band channels the Grid3 cutoff changes
    # at 175 and 308 kb/s. All detail corrections are neutral, so each
    # profile reconstructs the same tones, bass and residual impulses.
    left = {(b, 127 - b): 1 for b in range(32)}
    right = {(b, 9 + 3 * b): (-1) ** b for b in range(32)}
    units = []
    for rate, detail in ((308000, 32), (307999, 24), (174999, 21), (175000, 24), (308000, 32)):
        data = content() + residual_chunks(left, right, detail=detail)
        for init in (2, 1, 0):
            units.append(wrap(data, bitrate=rate, scaled=160000, init=2 if repeat_headers else init,
                              static=repeat_headers or not units))
    return tuple(units)


def embedded_unit(*, init=2, static=True, residual=b'', surround=b'', flags=0x14, sample_code=12):
    # The full-band slots begin with two independently coded mix channels.
    # The original channels carry five distinct, higher-frequency tones.
    ecs = chunk(11, le(0, 7) * 2)
    lfe = subwoofer(96 if flags in (4, 12) else 64)
    # Table 9-20: full Grid3 detail for seven coded channels starts at 396 kb/s.
    return wrap(ecs + lfe + tonal(7) + residual + surround, flags=flags | 0x20, bitrate=448000,
                sample_code=sample_code, init=init, static=static)


def wide_mix(groups, full, *, init=2, residual=b''):
    # Table 9-17. The last two bed channels lead the tones. A secondary
    # contribution at dAmp=1, dPh=0 gives each mix lane its tonal(2) level.
    coded = full + 2
    tones = ''
    for side in (0, 1):
        lead = coded - 1 - side
        tones += '010001' + le(5, 4) + le(lead, (coded - 1).bit_length()) + '000000'
        tones += '0' * side + '10001' + '0' * (coded - 2 - side)
    data = chunk(14, le(38, 6) * 6) + chunk(21, tones + '011010')
    ecs = chunk(11, le(0, 7) + le(32, 7) + '0' * (full * 32 * 4))
    lfe = subwoofer() if groups & 8 else b''
    return wrap(ecs + lfe + data + residual, groups=groups, flags=0x34, bitrate=576000,
                init=init, static=init == 2)


def write_header(path):
    # The C11 and Python host suites use the same deterministic input as the CLI.
    frame = access_unit()
    values = ','.join(map(str, frame.rstrip(b'\0')))
    path.write_text(f'constexpr unsigned char express_frame[{len(frame)}]{{{values}}};\n', encoding='ascii')


def run(tool, stream, mode='dts-express', *, preroll=0, reject=False, options=()):
    with tempfile.TemporaryDirectory() as directory:
        source = Path(directory) / 'test.dts'
        target = Path(directory) / 'test.f32le'
        source.write_bytes(stream)
        result = subprocess.run([tool, 'decode', mode, source, target, '--preroll', str(preroll), *options],
                                capture_output=True)
        if reject:
            if result.returncode != int(reject) or target.exists():
                raise AssertionError(f'unexpected output for invalid LBR stream: {result}')
            return
        if result.returncode:
            raise AssertionError(result.stderr)
        meta = json.loads(result.stdout)
        pcm = target.read_bytes()
        if len(pcm) != meta['channels'] * meta['frames'] * 4:
            raise AssertionError(meta)
        return meta, pcm


def check(tool, native):
    info, raw = run(tool, access_unit() * 8, 'dts-express' if native else 'dts')
    samples = list(struct.iter_unpack('<6f', raw))
    if (info['backend_profile'] != ('native_express' if native else 'express')
            or info['fallback_units'] or info['sample_rate'] != 48000
            or info['speakers'] != ['FL', 'FR', 'FC', 'LFE', 'Ls', 'Rs'] or len(samples) != 8 * 4096):
        raise AssertionError(info)
    check_planes(samples[-4096:], (32, 64, 160, 4, 96, 128))
    if native:
        continuation(tool, raw)
        dense_tonal_tail(tool)
        lfe_precision(tool)
        residual(tool)
        clocks(tool)
        embedded(tool)
        multichannel(tool)


def amplitude(samples, k):
    c = 2 * math.cos(2 * math.pi * k / len(samples))
    a = b = 0.
    for sample in samples:
        a, b = sample + c * a - b, a
    return 2 * math.sqrt(a * a + b * b - c * a * b) / len(samples)


def check_planes(samples, bins):
    for channel, plane in enumerate(zip(*samples)):
        levels = [amplitude(plane, k) for k in bins]
        assert levels[channel] > max(0.01, *levels[:channel], *levels[channel + 1:]), (channel, levels)


def continuation(tool, raw):
    data = content()
    first = access_unit()
    for tail in (b'\0', b'\x80', b'\x80\0'):
        short = data + tail
        unit = (first[:52] + bytes([6, len(short)]) + short).ljust(4096, b'\0')
        assert run(tool, unit)[1] == raw[:4096 * 6 * 4]
    for init in (1, 0):
        rest = wrap(data, init=init, static=False, checksum=False)
        stream = first + rest * 7
        assert run(tool, stream)[1] == raw
        assert run(tool, stream, preroll=3)[1] == raw[3 * 4096 * 6 * 4:]
        run(tool, wrap(data, init=init), reject=True)
    units = bitrate_units()
    expected = run(tool, units[0] * len(units))[1]
    assert run(tool, b''.join(units))[1] == expected
    assert run(tool, b''.join(units), preroll=8)[1] == expected[8 * 4096 * 6 * 4:]
    bad_sum = bytearray(first)
    bad_sum[55] ^= 1
    for invalid in (bad_sum, wrap(data, flags=8), wrap(data + chunk(14, le(1, 6) * 6)),
                    wrap(data[54:]), wrap(bytes.fromhex('950fff')), wrap(data, sample_code=13)):
        run(tool, first + invalid, reject=True)


def dense_tonal_tail(tool):
    # A long left tone reaches into AU 2. In the meantime the right
    # channel adds 16 tones per slot, 16 slots per AU, for two AUs.
    left = wrap(tonal(2, leaders=(0,)), groups=2)
    # Table 9-17. Frequency step 11, FR, level 2 + scale, phase 0, no FL.
    event = '01111100' '1' '000' '000' '0'
    short = chunk(17, (event * 16 + '1') * 16)
    right = wrap(chunk(14, le(20, 6) * 6) + short, groups=2)
    empty = wrap(b'', groups=2)

    def last(first, rest):
        info, pcm = run(tool, first + rest * 2, preroll=2)
        assert info['speakers'] == ['FL', 'FR'] and info['frames'] == 4096
        return tuple(zip(*struct.iter_unpack('<ff', pcm)))

    # The 513th event must leave the still audible first event intact.
    left_tail, right_tail = last(left, right)
    assert left_tail == last(left, empty)[0] and right_tail == last(empty, right)[1]
    assert any(left_tail) and any(right_tail)


def lfe_precision(tool):
    # The two step indices (52 and 95) are both valid. The first 35
    # bytes alone cannot distinguish a narrow LFE from a truncated wide one.
    prefix = bytes((0, 0, 52, 95))
    narrow, wide = prefix.ljust(35, b'\0'), prefix.ljust(52, b'\0')

    def frame(data, bits=24):
        payload = bytes((10, len(data))) + data + tonal(5)
        return wrap(payload, depth=bits)

    override = ('--lbr-lfe-bits', '16')
    raw = frame(narrow)
    run(tool, raw, reject=True)
    expected = run(tool, frame(narrow, 16) * 3)[1]
    info, decoded = run(tool, raw * 3, options=override)
    assert decoded == expected and info['lbr_lfe_bits_override'] == 16
    assert any(lfe for _, _, _, lfe, _, _ in struct.iter_unpack('<6f', decoded))
    assert run(tool, raw * 3, options=override, preroll=2)[1] == expected[2 * 4096 * 6 * 4:]
    # Reverse the mismatch without reducing the 24-bit ExSS ceiling.
    wide16 = bytearray(frame(wide))
    wide16[36 + 10] &= ~1
    run(tool, wide16, reject=True)
    assert run(tool, wide16, options=('--lbr-lfe-bits', '24'))[1] == run(tool, frame(wide))[1]

    bad_sum = bytearray(raw)
    bad_sum[60] ^= 1
    for wrong in (frame(narrow[:-1]), frame(narrow[:2] + b'\xff' + narrow[3:]), bad_sum,
                  raw + frame(wide), wrap(tonal(2), groups=2)):
        run(tool, wrong, options=override, reject=True)
    run(tool, frame(wide, 16), options=('--lbr-lfe-bits', '24'), reject=True)
    run(tool, raw, options=('--lbr-lfe-bits', '20'), reject=2)
    run(tool, embedded_unit(), 'dts-express-stereo', options=override, reject=2)


def residual(tool):
    def signal(left, right=None):
        channels = 1 if right is None else 2
        unit = wrap(residual_chunks(left, right), groups=channels)
        meta, raw = run(tool, unit * 2)
        assert meta['channels'] == channels and meta['frames'] == 8192
        return list(zip(*struct.iter_unpack(f'<{channels}f', raw)))

    # Separated all-band impulses exercise both members of a coded pair
    # and the two halves of the time-sample data. Compare to isolated mono.
    left = {(i, 32): 1 for i in range(32)}
    right = {(i, 64): 1 for i in range(32)}
    a, b = signal(left, right)
    assert a == signal(left)[0] and b == signal(right)[0]
    for plane, centre in ((a, 1152), (b, 2176)):
        assert max(range(4096), key=lambda i: abs(plane[i])) == centre
        assert 0.8 < abs(plane[centre]) < 0.9
    assert not any(signal({})[0])
    plain, reordered = crossed_bands()
    assert run(tool, plain * 2) == run(tool, reordered * 2)

    # The two layers share one synthesis bank. An impulse near the end
    # of the AU has a nonzero response in the next, otherwise quiet AU.
    late = residual_chunks({(i, 127): (-1) ** i for i in range(32)})

    def mix(data):
        stream = wrap(data, groups=1) + wrap(b'', groups=1) * 2
        return list(struct.iter_unpack('<f', run(tool, stream)[1]))

    wave, tone, both = mix(late), mix(tonal(1)), mix(late + tonal(1))
    assert max(abs(x) for x, in wave[4096:]) > 0.01
    assert max(abs(x + y - z) for (x,), (y,), (z,) in zip(wave, tone, both)) < 1e-6


def crossed_bands():
    left = {(i, 32 + 3 * i): (-1) ** i for i in range(32)}
    right = {(31 - i, 32 + 3 * i): 1 for i in range(32)}
    order = list(range(32))
    order[6], order[18] = order[18], order[6]
    return tuple(wrap(residual_chunks(left, right, order=slots), groups=2) for slots in (None, order))


def clocks(tool):
    rates = [(0, 8000), (10, 12000), (1, 16000), (5, 22050),
             (11, 24000), (2, 32000), (6, 44100), (12, 48000)]
    for code, rate in rates:
        size = 1024 if rate < 16000 else 2048 if rate < 32000 else 4096
        modes = [(0x14, size), (0x08, size)]
        if rate >= 16000:
            modes.append((0x10, size))
        if rate >= 32000:
            modes.append((0x18, size))
        if rate in (12000, 24000, 48000):
            modes.extend([(0x04, size * 3 // 2), (0x0c, size * 3 // 2)])
        for flags, count in modes:
            first = wrap(tonal(1), groups=1, sample_code=code, depth=16, flags=flags)
            stream = first + wrap(tonal(1), groups=1, static=False, init=0) * 3
            info, raw = run(tool, stream)
            assert info['sample_rate'] == rate and info['frames'] == 4 * count and info['speakers'] == ['FC']
            plane = [x for x, in struct.iter_unpack('<f', raw[-4 * count:])]
            assert 0.026 < amplitude(plane, 32) < 0.027, (flags, rate)
            assert run(tool, stream, preroll=2)[1] == raw[8 * count:]

    # Table 9-58, group 4. The last valid 11-line kernel and the first
    # kernel to spill above the coded band, on the same 48 kHz clock.
    scales = chunk(14, le(37, 6) * 6)
    for flags, last, outside in [(0x18, '15043648c002', '1504364ac002'),       # 351 / 352
                                 (0x10, '15048248062c', '15048258062c'),       # 863 / 864
                                 (0x08, '15058232196001', '15058272196001')]:  # 1887 / 1888
        unit = wrap(scales + bytes.fromhex(last), groups=1, flags=flags)
        assert any(run(tool, unit * 2)[1])
        run(tool, wrap(scales + bytes.fromhex(outside), groups=1, flags=flags), reject=True)
    # Reserved flags, fewer than four coded bands, or a duration that
    # cannot fit the ExSS reference clock.
    for code, flags in [(12, 0), (12, 0x1c), (0, 16), (10, 16), (1, 24), (11, 24), (6, 4), (5, 12)]:
        run(tool, wrap(tonal(1), groups=1, sample_code=code, flags=flags), reject=True)
    for code, flags in ((12, 4), (10, 12)):
        longer = wrap(tonal(1), groups=1, sample_code=code, flags=flags)
        run(tool, extension_header(groups=1, sample_code=code) + longer[36:], reject=True)


def embedded(tool):
    def compare(groups, flags, profile=0xc0, *, joint=False, shared=False):
        lfe = subwoofer(96 if flags in (4, 12) else 64)
        stream, direct = stereo_pairs(groups, flags, wrap, lfe, profile=profile, joint=joint, shared=shared)
        info, raw = run(tool, stream)
        assert any(raw) and (info, raw) == run(tool, direct)
        for n in (1, 2):
            assert run(tool, stream, preroll=n)[1] == raw[n * len(raw) // 3:]

    for groups, flags in [(3, 8), (6, 16), (7, 24), (11, 4), (14, 12), (15, 20)]:
        compare(groups, flags)
    compare(7, 20, 0xd8)  # Two different packed quantizers before the envelopes.
    compare(7, 16, 0xe0)  # Both time-sample passes including reordered bands.

    compare(15, 12, joint=True)  # 6,144 samples per channel with LFE.
    compare(7, 16, 0xe0, joint=True)  # M/S plus secondary swaps in reordered TS2 bands.

    compare(15, 16, 0xe0, joint=True, shared=True)

    # Auxiliary tones at 32 and 64 must stay out of the original 5.1 bed.
    ecs = chunk(11, le(0, 7) + le(32, 7) + '0' * (5 * 32 * 4))
    stream = wrap(ecs + subwoofer() + tonal(7), flags=0x34) * 4
    info, raw = run(tool, stream)
    assert info['speakers'] == ['FL', 'FR', 'FC', 'LFE', 'Ls', 'Rs']
    check_planes(list(struct.iter_unpack('<6f', raw[-4096 * 24:])), (96, 128, 224, 4, 160, 192))
    for unit in (wrap(ecs + content()), wrap(content(), flags=0x34), wrap(content(), flags=0x54),
                 wrap(chunk(11, '0' * 38) + content(), flags=0x54),
                 wrap(ecs + subwoofer(), flags=0x28)):
        run(tool, unit, reject=True)

    mode = 'dts-express-stereo'
    # Compare independent stereo coding to the authored mix, including
    # inherited headers and the overlap of tones with residual impulses.
    impulses = residual_chunks({(0, 127): 1, (12, 72): -1}, {(1, 18): -1, (17, 112): 1})
    for code, flags in ((12, 0x14), (6, 8), (12, 4), (12, 12), (12, 16)):
        residual = impulses if flags == 0x14 else b''
        coded = b''.join(embedded_unit(flags=flags, sample_code=code, residual=residual,
                                        init=init, static=init == 2) for init in (2, 1, 0))
        stereo = wrap(tonal(2) + residual, groups=2, flags=flags, sample_code=code)
        reference, expected = run(tool, stereo * 3)
        info, pcm = run(tool, coded, mode)
        assert info == dict(reference, backend_profile='native_express_stereo')
        assert any(pcm) and pcm == expected
        assert run(tool, coded, mode, preroll=1)[1] == expected[len(expected) // 3:]
    reference, expected = run(tool, wrap(tonal(2) + impulses, groups=2) * 3)
    for mask, full in ((0x1f, 6), (0x843, 7), (0x84b, 7), (0x85b, 8)):
        coded = b''.join(wide_mix(mask, full, init=i, residual=impulses) for i in (2, 1, 0))
        info, pcm = run(tool, coded, mode)
        assert info == dict(reference, backend_profile='native_express_stereo') and pcm == expected
        assert run(tool, coded, mode, preroll=2)[1] == expected[2 * 4096 * 8:]
        run(tool, coded, reject=True)  # The original bed needs a separate speaker mapping.
    for mask, full in ((0x100f, 6), (0x84f, 9)):  # LFE2, too many coded channels
        run(tool, wide_mix(mask, full), mode, reject=True)
    # A stereo request must never synthesize a missing mix from the bed.
    for data in (access_unit(), wrap(tonal(2), groups=2), wrap(content(), flags=0x34)):
        run(tool, data, mode, reject=True)
    # A missing prediction layer in the original bed does not take
    # away a complete stereo pair. The frame checksum covers both.
    broken_bed = embedded_unit(surround=chunk(81, '0' * 8))
    run(tool, broken_bed, reject=True)
    assert run(tool, broken_bed, mode)[1] == run(tool, embedded_unit(), mode)[1]
    damaged = bytearray(broken_bed)
    damaged[-1] ^= 1
    run(tool, damaged, mode, reject=True)


def ecs_signals(leaders=(0, 1, 2, 3, 6, 4, 5)):
    # The mix carries tonal(5) and a pair of separated impulses. The
    # remaining two signals begin at frequency 384 (distance symbol 26).
    pulses = residual_chunks({(0, 127): 1, (10, 85): -1}, {(1, 24): 1, (4, 84): 1})
    first = '010000010100101' + '001' + le(26, 5) + le(5, 6)
    return (tonal(7, leaders=leaders) + subwoofer() + pulses,
            wrap(content() + pulses), wrap(tonal(2, first_step=first), groups=2))


def multichannel(tool):
    # Re-encode the two rear signals at different slots. Contributor IDs
    # 0,2,5 mean centre, right surround, left surround for both orders.
    codes = (coefficients(5, 2, (7, 13, 41, 55), (8,)),
             coefficients(2, 8, (1, 0, 13, 42), (0,)),
             coefficients(0, 5, (0, 1, 31, 61), (1,)))
    # Independent forward equations, expressed in dB by output channel.
    gains = ((-3.5, {4: (-3, -6), 5: (-20, -34)}),
             (0, {5: (0, None)}),
             (0, {2: (None, 0), 4: (-15, -40)}))

    def linear(db):
        return 0 if db is None else 10 ** (db / 20)

    for mask, pair, leaders in ((0x84b, ('Lss', 'Rss'), (0, 1, 2, 3, 6, 4, 5)),
                                (0x4f, ('Ls', 'Rs'), (0, 1, 4, 5, 6, 2, 3))):
        data, direct, extension = ecs_signals(leaders)
        outputs = ['FL', 'FR', 'FC', 'LFE', *pair, 'Lsr', 'Rsr']
        order = [0, 1, 4, 5, 2, 6, 7]
        slots = [order[leaders.index(i)] for i in range(7)] + [3]
        source = [outputs[j] for j in slots[:-1]]
        embedded = ['_' if j >= 6 else outputs[j] for j in slots[:-1]]
        bound = ('--lbr-source-order', ','.join(source))
        selected = ('--lbr-source-order', ','.join(embedded))
        matrix = (*bound, '--lbr-contributors', f'FC,_,{pair[1]},_,_,{pair[0]}')
        units = [wrap(code + data, flags=0x54, groups=mask, bitrate=512000, init=init, static=init == 2)
                 for code, init in zip(codes * 2, (2, 1, 0, 1, 0, 1))]
        stream = b''.join(units)
        bed = run(tool, direct * 6)[1]
        rear = run(tool, extension * 6)[1]
        direct_planes = [*zip(*struct.iter_unpack('<6f', bed)), *zip(*struct.iter_unpack('<2f', rear))]
        assert all(any(ch) for ch in direct_planes)

        info, raw = run(tool, stream, 'dts-express-coded')
        assert info['speakers'] == [None] * 7 + ['LFE']
        assert list(zip(*struct.iter_unpack('<8f', raw))) == [direct_planes[j] for j in slots]
        info, pcm = run(tool, stream, options=selected)
        assert info['backend_profile'] == 'native_express_embedded_51' and info['speakers'] == outputs[:6]
        assert info['lbr_source_order'] == [None if name == '_' else name for name in embedded]
        assert pcm == bed
        plain = wrap(data, groups=mask, bitrate=512000)
        info, pcm = run(tool, plain * 6, options=bound)
        assert info['speakers'] == outputs and list(zip(*struct.iter_unpack('<8f', pcm))) == direct_planes
        # An independent stereo pair shifts all seven original slots.
        # Its two voices stay outside both the slot export and the bed.
        stereo = chunk(11, '0' * 14) + subwoofer() + tonal(9, leaders=[i + 2 for i in leaders])
        original = wrap(subwoofer() + tonal(7, leaders=leaders), groups=mask)
        mixed = wrap(stereo, groups=mask, flags=0x34)
        for selector, options in (('dts-express', bound), ('dts-express-coded', ())):
            assert run(tool, mixed * 3, selector, options=options) == run(tool, original * 3, selector, options=options)

        mode = 'dts-express-ecs-v1'
        info, pcm = run(tool, stream, mode, options=matrix)
        assert info['backend_profile'] == 'ooa_express_ecs_v1' and info['speakers'] == outputs
        assert info['lbr_source_order'] == source and info['lbr_contributors'] == ['FC', None, pair[1], None, None, pair[0]]
        actual = list(zip(*struct.iter_unpack('<8f', pcm)))
        assert actual[6:] == direct_planes[6:]
        # Fold every reconstructed sample back into the authored mix.
        for au, (scale, rows) in enumerate(gains * 2):
            interval = range(4096 * au, 4096 * (au + 1))
            for channel in range(6):
                a, b = map(linear, rows.get(channel, (None, None)))
                error = max(abs(linear(scale) * (actual[channel][i] + a * actual[6][i] + b * actual[7][i])
                                - direct_planes[channel][i]) for i in interval)
                assert error < 3e-8, (mask, au, channel, error)
        assert run(tool, stream, mode, options=matrix, preroll=3)[1] == pcm[3 * 4096 * 32:]

        run(tool, stream, reject=True)
        run(tool, stream, 'dts-native-auto', reject=True)
        run(tool, stream, options=bound, reject=True)
        run(tool, stream, mode, options=bound, reject=2)
        run(tool, stream, mode, options=selected + matrix[2:], reject=True)
        run(tool, stream, mode, options=(*bound, '--lbr-contributors', 'FC'), reject=True)
        run(tool, stream, mode, options=(*bound, '--lbr-contributors', 'FC,_,Lsr,_,_,FL'), reject=True)
        run(tool, plain, mode, options=matrix, reject=True)
        run(tool, plain, options=(bound[0], 'FL,FL,' + ','.join(source[2:])), reject=True)
        run(tool, wrap(codes[0] + data, groups=mask, flags=0x74), 'dts-express-coded', reject=True)
        for ecs in (coefficients(5, 2, (7, 13, 41, 55), (8, 9, 10)),
                    coefficients(5, 2, (7, 13, 62, 55), (8,)), b''):
            bad = wrap(ecs + data, groups=mask, flags=0x54, bitrate=512000)
            run(tool, units[0] + bad, mode, options=matrix, reject=True)


def reference(tool, ffmpeg):
    # Compare independent input processes. Neither executable shares the
    # other one's interpolation filter or IMDCT implementation.
    def compare(label, unit, repeats, minimum, mode='dts-express', *, reference_stream=None, options=()):
        stream = unit * repeats
        info, raw = run(tool, stream, mode, options=options)
        ref = subprocess.check_output([ffmpeg, '-v', 'error', '-xerror', '-nostdin', '-f', 'dts',
                                       '-i', '-', '-f', 'f32le', '-'], input=reference_stream or stream)
        assert len(raw) == len(ref)
        actual = array('f', raw)
        expected = array('f', ref)
        if sys.byteorder == 'big':
            actual.byteswap()
            expected.byteswap()
        snr = []
        for ch in range(info['channels']):
            x, y = actual[ch::info['channels']], expected[ch::info['channels']]
            power = sum(s * s for s in y)
            error = sum((a - b) ** 2 for a, b in zip(x, y))
            assert power > 0 and error <= power * 10 ** (-minimum / 10), (label, ch, power, error)
            snr.append(10 * math.log10(power / error) if error else math.inf)
        print(f'{label}: {len(actual)} samples, SNR {min(snr):.2f}..{max(snr):.2f} dB')

    compare('5.1 tones and LFE', access_unit(), 8, 42)
    compare('5.1 residual profile changes', b''.join(bitrate_units(repeat_headers=True)), 1, 42)
    compare('embedded stereo tones', embedded_unit(), 8, 42, 'dts-express-stereo')
    compare('7.1 embedded stereo', wide_mix(0x84b, 7), 8, 42, 'dts-express-stereo')
    # FFmpeg rejects 0x40. Cross-check its independent direct 5.1 and
    # stereo inputs against the mix and extra signals, respectively.
    data, bed, rear = ecs_signals()
    ecs = wrap(coefficients(5, 2, (7, 13, 41, 55), (8,)) + data, groups=0x84b, flags=0x54, bitrate=512000)
    compare('0x40 mix vs direct 5.1', ecs, 6, 42, reference_stream=bed * 6,
            options=('--lbr-source-order', 'FL,FR,Lss,Rss,_,_,FC'))
    compare('0x40 direct rear signals', rear, 6, 42)
    for flags in (8, 16):
        compare(f'5.1 bandwidth 1/{flags // 4}', wrap(content(), flags=flags), 4, 40)
    for mask in range(1, 8):
        count = (mask & 1) + (mask & 2) + ((mask & 4) >> 1)
        compare(f'full-band groups {mask}', wrap(tonal(count), groups=mask), 4, 42)
    plain, reordered = crossed_bands()
    compare('stereo residuals', plain, 2, 43)
    compare('reordered stereo residuals', reordered, 2, 43)

    # FFmpeg selects the authored stereo mix in an ECS stream. For
    # the original channels give it the equivalent direct coding instead.
    for groups, flags, profile in ((15, 20, 0xc0), (7, 20, 0xd8), (7, 16, 0xe0)):
        stream, direct = stereo_pairs(groups, flags, wrap, subwoofer(), profile=profile, joint=True)
        compare(f'ECS vs direct {profile:#x}', stream, 1, 42, reference_stream=direct)
        compare(f'ECS stereo {profile:#x}', stream, 1, 41, 'dts-express-stereo')

    shared, direct = stereo_pairs(15, 0x10, wrap, subwoofer(), profile=0xe0, joint=True, shared=True)
    compare('ECS shared vs direct', shared, 1, 42, reference_stream=direct)


def androidx(tool, path):
    # Near-silence, suitable for framing and reproducibility of the
    # inter-frame state. Musical amplitude is tested with the probes above.
    stream = path.read_bytes()
    if hashlib.sha256(stream).hexdigest() != '333aecf780dcc450457ee26980ccf888783a8456e99f2a2c6e34922e8eeedabf':
        raise ValueError('expected the demuxed sample_dts_hd.ts from AndroidX media PR 275')
    meta, raw = run(tool, stream)
    assert meta['backend_profile'] == 'native_express' and meta['fallback_units'] == 0
    assert meta['access_units'] == 11 and meta['frames'] == 45056 and meta['sample_rate'] == 48000
    assert meta['speakers'] == ['FL', 'FR', 'FC', 'LFE', 'Ls', 'Rs']
    for (value,) in struct.iter_unpack('<f', raw):
        assert abs(value) < 1e-5
    for n in (1, 5, 10):
        assert run(tool, stream, preroll=n)[1] == raw[n * 4096 * 6 * 4:]
    print('AndroidX: 11 AUs, 45,056 frames, three preroll cuts exact')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tool', nargs='?')
    parser.add_argument('--native', action='store_true')
    parser.add_argument('--ffmpeg', help='optional reference executable for --native')
    parser.add_argument('--androidx', type=Path, help='optional demuxed AndroidX LBR sample')
    parser.add_argument('--write-header', type=Path)
    args = parser.parse_args()
    if args.write_header:
        write_header(args.write_header)
    elif args.tool:
        check(args.tool, args.native)
        if args.ffmpeg:
            reference(args.tool, args.ffmpeg)
        if args.androidx:
            androidx(args.tool, args.androidx)
    else:
        parser.error('provide ooa_streams or --write-header')
