# SPDX-License-Identifier: Apache-2.0
"""Verify non-silent DTS extensions with FFmpeg and separately encoded mono signals."""
import argparse
from itertools import combinations
from pathlib import Path
from typing import NamedTuple
import struct
import subprocess
import sys
import tempfile

from dts_core_filter_reference import frame as mono32
from dts_core_96_filter_reference import frame as mono64
from dts_corpus import ALIASES, WAV_ORDER, protected
from fixtures.dts_embedded import CLOCKS, RATE_FIELDS, bits, multiplex
from streams_oracle import worker

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
from verify_audio import FloatWave  # noqa: E402

UNITS = 4
SFREQ = {8000: 1, 16000: 2, 32000: 3, 11025: 6, 22050: 7, 44100: 8, 12000: 11, 24000: 12, 48000: 13}
PRIMARY = (0, 1, 2, 3, 4)  # C, L, R, left and right surround, in coded order
LAYOUTS = {
    5: ('FC', 'FL', 'FR', 'Ls', 'Rs'),
    6: ('FC', 'FL', 'FR', 'Ls', 'Rs', 'BC'),
    7: ('FC', 'FL', 'FR', 'Lss', 'Rss', 'Lsr', 'Rsr'),
}
# Table E-2: full-band channels, correction, location of the extra channels
# (or of X96 for 5.1) and the native presentation under test.
CONSTRUCTIONS = {
    2:  (6, 'none', False, 'dts-es'),
    3:  (7, 'none', False, 'dts-hra'),
    4:  (5, 'x96',  False, 'dts-96-24'),
    5:  (7, 'none', True,  'dts-hra'),
    6:  (5, 'xbr',  False, 'dts-hra'),
    7:  (6, 'xbr',  False, 'dts-hra'),
    8:  (7, 'xbr',  False, 'dts-hra'),
    9:  (7, 'xbr',  True,  'dts-hra'),
    10: (5, 'x96',  True,  'dts-96-24'),
    11: (6, 'x96',  False, 'dts-96-24'),
    12: (7, 'x96',  False, 'dts-hra'),
    13: (7, 'x96',  True,  'dts-hra'),
}


def byte_pack(text, size=None):
    size = size or (len(text) + 7) // 8
    return int(text.ljust(8 * size, '0'), 2).to_bytes(size, 'big')


def pulse(ch, group, band):
    # The residual can reinforce or cancel a low-band pulse. Each
    # speaker has a different arrival time, including the two rears.
    position = (ch + 3 * group + (5 if band == 32 else band) + (ch // 8 if band == 1 else 0)) % 8
    sign = 1 if (ch + group + band) % 2 else -1
    return tuple(sign if i == position else 0 for i in range(8))


def block(samples):
    # Five-level quantizer, least significant digit first (table 5-29).
    return ''.join(f'{sum((v + 2) * 5**i for i, v in enumerate(samples[j:j+4])):010b}'
                   for j in (0, 4))


def coding(count):
    # Two active scalar bands, six-bit scales and five-bit allocations.
    return ('00000' * count + '00001' * count + '00000' * count +
            '101' * count + '110' * count + '1' * (24 * count))


def low(channels, au, *, primary=False, lfe=False, prediction=False):
    out = ''
    n = len(channels)
    for g in (2 * au, 2 * au + 1):
        if primary:
            out += '00000'  # one group, all eight samples valid
        out += ('10' * n + '0' * (12 * n)) if prediction and not g % 2 else '00' * n
        out += '00010' * (2 * n) + '101110' * (2 * n)
        if lfe:
            out += bits((32, 0x002800d8), (8, 90))  # LFF=2
        for ch in channels:
            out += block(pulse(ch, g, 0)) + block(pulse(ch, g, 1))
        out += '1' * 16
    return out


def xch(au):
    return byte_pack(bits((32, 0x5a5a5a5a), (10, 127), (4, 1), (3, 0)) +
                     coding(1) + low((5,), au), 128)


def set_header(text):
    size = (7 + len(text) + 7) // 8 + 2
    return protected(bits((7, size - 1)) + text)


def xxch(sets, au):
    # Tables 6-21, 6-23. Lsr folds into Rss with +1, Rsr into Lss with -1.
    data = []
    for channels in sets:
        mask = sum(2 << (ch - 5) for ch in channels)
        header = bits((3, len(channels) - 1), (5, mask), (2, 3), (6, 61))
        header += ''.join(bits((11, 0x400 if ch == 5 else 0x200)) for ch in channels)
        header += ''.join(bits((7, 125 if ch == 5 else 61)) for ch in channels)
        data.append(set_header(header + coding(len(channels))) + byte_pack(low(channels, au)))
    return xxch_frame(data, 11, 0x627)


def xxch_frame(data, width, primary):
    size = (46 + 14 * len(data) + width + 7) // 8 + 2
    frame = bits((32, 0x47004a03), (6, size - 1), (1, 1), (5, width - 1), (2, len(data) - 1))
    frame += ''.join(bits((14, len(part) - 1)) for part in data)
    return protected(frame + bits((width, primary)), 4) + b''.join(data)


def xbr(sets, au, bands=(1,), active=None):
    # Tables 6-12..16. ABITSH=2 uses half the step of Core ABITS=2.
    # Double the pulse index, reversing polarity in the second subframe.
    width = max(5, bands[-1].bit_length())
    allocation = ''.join('10' if band in bands else '00' for band in range(bands[-1] + 1))
    data = []
    for channels in sets:
        n = len(channels)
        text = ''
        for g in (2 * au, 2 * au + 1):
            text += '00' * n + allocation * n + '110' * n + '101110' * (n * len(bands))
            for ch in channels:
                gain = (-2 if g % 2 else 2) if active is None or ch in active else 0
                for band in bands:
                    text += block([gain * x for x in pulse(ch, g, band)])
            text += '1' * 16
        data.append(byte_pack(text))
    frame = bits((32, 0x655e315e), (6, 19), (2, len(sets) - 1))
    frame += ''.join(bits((14, len(part) - 1)) for part in data) + '0'
    for channels in sets:
        frame += bits((3, len(channels) - 1), (2, width - 5)) + bits((width, bands[-1])) * len(channels)
    return protected(frame.ljust(18 * 8, '0'), 4) + b''.join(data)


class Join96(NamedTuple):
    code: int


def x96(sets, au, embedded, prediction=False):
    # Tables 6-1..10. Revision 8. A channel sends a pulse in band 32
    # or copies it from the source selected by its three-bit JOINX96.
    data = []
    for channels in sets:
        n = len(channels)
        active = [ch for ch in channels if not isinstance(ch, Join96)]
        header = '0' + ''.join('011111' if isinstance(ch, Join96) else '100000' for ch in channels)
        header += ''.join(bits((3, ch.code if isinstance(ch, Join96) else 0)) for ch in channels)
        header += '101' * n + '111' * n + '1' * (12 * n)
        audio = ''
        for g in (2 * au, 2 * au + 1):
            # Predict the first subframe from the preceding AU's pulse.
            predict = prediction and not g % 2
            audio += (('1' * len(active) + '0' * (12 * len(active))) if predict else '0' * len(active))
            audio += '011' * len(active) + '101110' * len(active)
            audio += '101' * (n - len(active)) + '000000' * (n - len(active))  # Unity joint gain
            audio += ''.join(block(pulse(ch, g, 32)) for ch in active) + '1' * 16
        if embedded:
            return byte_pack(bits((32, 0x1d95f262), (12, 127), (4, 8)) + header + audio, 128)
        data.append(set_header(header) + byte_pack(audio))
    size = (45 + 15 * len(sets) + 7) // 8 + 2
    frame = bits((32, 0x1d95f262), (6, size - 1), (4, 8), (1, 1), (2, len(sets) - 1))
    frame += ''.join(bits((12, len(part) - 1)) for part in data)
    frame += ''.join(bits((3, len(channels) - 1)) for channels in sets)
    return protected(frame, 4) + b''.join(data)


def core_frame(au, channels, mode, rate=48000, *, tail=b'', ext_id=0, es=False, sum_front=False, sum_surround=False,
               history=False, prediction=False, lfe=True):
    n = len(channels)
    main = bits((32, 0x7ffe8001), (7, 126), (7, 15), (14, 191 + len(tail)),
                (6, mode), (4, SFREQ[rate]), (5, 29), (5, 0),
                (3, ext_id), (1, bool(tail)), (1, 0), (2, 2 * lfe), (1, history or prediction), (1, 0), (4, 7),
                (2, 0), (3, 5 if es else 6), (1, sum_front), (1, sum_surround), (4, 0), (4, 1), (3, n - 1))
    audio = low(channels, au, primary=True, lfe=lfe, prediction=prediction)
    return byte_pack(main + coding(n) + audio, 192) + tail


def unit(au, count, layer, rate, *, external, es, split=False, wide=True,
         high_sets=None, prediction=False, xbr_channels=None):
    # Sections 6.3.1 and 6.3.8. XBR covers the channels in the Core substream.
    sets = (tuple(range(5, count)),) if count > 5 else ()
    if split:
        sets = ((6,), (5,)) if au % 2 else ((5,), (6,))
    rear = xxch(sets, au) if count == 7 else b''
    high = x96(high_sets or (PRIMARY, *sets), au, count == 5 and not external, prediction) if 'x96' in layer else b''
    bands = (1, 32, 63) if high and wide else (1,)
    residual = xbr((PRIMARY,) if external else (PRIMARY, *sets), au, bands, xbr_channels) if 'xbr' in layer else b''
    tail, ext_id, mask = b'', 0, 1
    if count == 6:
        tail, mask = xch(au), 9
    elif count == 7 and not external:
        tail, ext_id, mask, rear = rear, 6, 3, b''
    elif count == 5 and not external and high:
        tail, ext_id, mask, high = high, 2, 5, b''
    core = core_frame(au, PRIMARY, 9, rate, tail=tail, ext_id=ext_id, es=count == 6 and es,
                      history=prediction)
    groups = {5: 0x0f, 6: 0x1f, 7: 0x84b}[count]
    return components(core, mask, count + 1, rate, groups, residual, rear, high)


def components(core, mask, count, rate, groups, residual, rear, high):
    if not (residual or high or rear):
        return core

    payload, sizes = b'', ''
    for flag, component in ((32, residual), (64, rear), (128, high)):
        if component:
            mask |= flag
            part = component + bytes(-len(component) % 4)
            sizes += bits((12 if flag == 128 else 14, len(part) - 1))
            payload += part
    code, clock = RATE_FIELDS[rate * (2 if mask & 0x84 else 1)]
    descriptor = bits((3, 0), (5, 23), (4, code), (8, count - 1), (1, 1), (1, 0))
    width = 16 if groups > 0xfff else 12
    descriptor += '0' * (count > 6) + bits((1, 1), (2, width // 4 - 1), (width, groups), (7, 0), (12, mask)) + sizes
    return core + bytes(-len(core) % 4) + multiplex([(descriptor, payload)], order=[0], masks=[1],
                                                   links=[0], clock=clock, ticks=512 * CLOCKS[clock] // rate)


def planes(raw, roles, frames):
    if len(raw) != 4 * len(roles) * frames:
        raise AssertionError(f'expected {frames} frames for {roles}, got {len(raw)} bytes')
    rows = struct.iter_unpack(f'<{len(roles)}f', raw)
    return {role: tuple(sample * 2**23 for sample in plane) for role, plane in zip(roles, zip(*rows))}


def native(tool, mode, stream, roles, rate, frames, coding=None):
    options = ('--joint-coding', coding) if coding else ()
    raw, info = worker(tool, mode, stream, 'decode', options=options)
    profile = {'dts-native-auto': 'native_hra', 'dts': 'hd_hra'}.get(mode, mode.replace('dts-', 'native_').replace('-', '_'))
    if (info['backend_profile'] != profile or info['access_units'] != UNITS or info['fallback_units'] or
            info['sample_rate'] != rate or info['frames'] != frames or
            info['channels'] != len(roles) or info['speakers'] != list(roles)):
        raise AssertionError(f'{mode} expected {roles}, {rate} Hz, {frames} frames, got {info}')
    return planes(raw, roles, frames)


def external_decode(ffmpeg, stream, roles, rate, frames, floating=False):
    command = [ffmpeg, '-nostdin', '-v', 'error', '-xerror']
    command += ['-cpuflags', '0'] if floating else ['-flags', '+bitexact']
    command += ['-f', 'dts', '-i', 'pipe:0', '-c:a', 'pcm_f32le']
    with tempfile.TemporaryDirectory() as directory:
        output = Path(directory) / 'reference.wav'
        subprocess.run([*command, output], input=stream, check=True)
        with FloatWave(output) as wave:
            actual = (wave.sample_rate, wave.channels, wave.channel_mask, wave.frames)
            mask = {6: 0x60f, 7: 0x70f, 8: 0x63f}[len(roles)]
            if actual != (rate, len(roles), mask, frames):
                raise AssertionError(f'FFmpeg returned {actual} for {roles} at {rate} Hz')
            pcm = planes(wave.read(frames), WAV_ORDER[len(roles)], frames)
    return {role: pcm[ALIASES.get(role, role)] for role in roles}


def mono(tool, ch, layer, ffmpeg=None, *, sum_front=False, sum_surround=False, band2=None):
    # Encode the final subband values directly, without any XBR, XCh
    # or XXCH. Tables D.1.1, D.2.1 and D.2.2 give 144544 in Q23 for
    # Core +1 and XBR +2 at scale 46. Alternate addition and cancellation.
    stream = bytearray()
    for au in range(UNITS):
        def sample(t, band, i=au):
            g = 2 * i + t // 8
            if band == 2 and band2:
                return pulse(band2[i], g, band)[t % 8]
            value = pulse(ch, g, band)[t % 8]
            if (sum_front and i % 2) or (sum_surround and i // 2):
                pair = (1, 2) if sum_front else (3, 4)
                mid, side = (pulse(channel, g, band)[t % 8] for channel in pair)
                value = mid + side if ch == pair[0] else mid - side
            if layer == 'xbr+x96' and band == 63:
                return -value if g % 2 else value  # XBR alone in the top band.
            if band not in (0, 1, 32):
                return 0
            if 'xbr' in layer and band in (1, 32):
                return 0 if g % 2 else 2 * value
            return value

        stream += mono64([46] * 64, sample) if 'x96' in layer else mono32(0, [46] * 32, sample)
    return decode_mono(tool, stream, 'x96' in layer, ffmpeg)


def decode_mono(tool, stream, doubled, ffmpeg):
    mode = 'dts-96-24' if doubled else 'dts-core'
    factor = 2 if doubled else 1
    frames = 512 * factor * UNITS
    if ffmpeg:
        raw = subprocess.check_output([ffmpeg, '-nostdin', '-v', 'error', '-xerror', '-flags', '+bitexact',
                                       '-f', 'dts', '-i', 'pipe:0', '-f', 'f32le', 'pipe:1'], input=stream)
        return planes(raw, ['FC'], frames)['FC']
    return native(tool, mode, stream, ['FC'], 48000 * factor, frames)['FC']


def expected(monos, count, layer, external, es):
    rear = 'x96' if 'x96' in layer else 'none'
    ref = {role: monos[ch, rear if external and ch >= 5 else layer]
           for ch, role in enumerate(LAYOUTS[count])}
    if count == 6 and es:
        for role in ('Ls', 'Rs'):
            ref[role] = tuple(side - (centre * 23170 + 16384) // 32768
                              for side, centre in zip(ref[role], ref['BC']))
    if count == 7:
        ref['Lss'] = tuple(side + rear for side, rear in zip(ref['Lss'], ref['Rsr']))
        ref['Rss'] = tuple(side - rear for side, rear in zip(ref['Rss'], ref['Lsr']))
    return ref


def check(label, actual, reference):
    for role, values in reference.items():
        if actual[role] != values:
            i = next(i for i, pair in enumerate(zip(actual[role], values)) if pair[0] != pair[1])
            raise AssertionError(f'{label}, {role} frame {i}: {actual[role][i]} vs {values[i]} Q23')


def combined(tool, ffmpeg):
    # Table 7-15. These component masks have no numbered Table E-2 entry.
    cases = ((0x025, 5, False), (0x0a1, 5, True), (0x0a9, 6, False),
             (0x0a3, 7, False), (0x0e1, 7, True))
    frames = 1024 * UNITS
    # FFmpeg 9.1 rejects more than 32 active XBR bands. For the 64-band
    # case encode the final values directly in an independent X96 stream.
    monos = {(ch, 'xbr+x96'): mono(tool, ch, 'xbr+x96', ffmpeg) for ch in range(7)}
    for ch in (5, 6):
        monos[ch, 'x96'] = mono(tool, ch, 'x96', ffmpeg)
    full, fixed, split_samples = 0, 0, 0
    for base in (44100, 48000):
        for mask, count, external in cases:
            roles = ('FL', 'FR', 'FC', 'LFE', *LAYOUTS[count][3:])
            for es in ((True, False) if count == 6 else (False,)):
                label = f'{base} Hz mask {mask:#05x}, ES={es}'
                args = dict(external=external, es=es)
                stream = b''.join(unit(i, count, 'xbr+x96', base, **args) for i in range(UNITS))
                actual = native(tool, 'dts-hra', stream, roles, base * 2, frames)
                check(label + ' mono', actual, expected(monos, count, 'xbr+x96', external, es))
                full += count * frames
                if mask == 0x025:
                    # Both explicit compatible presentations can ignore
                    # the separate XBR, each at its own playback clock.
                    plain = b''.join(unit(i, count, 'x96', base, **args) for i in range(UNITS))
                    for mode, factor in (('dts-core', 1), ('dts-96-24', 2)):
                        clock, length = base * factor, 512 * UNITS * factor
                        check(label + ' ' + mode, native(tool, mode, stream, roles, clock, length),
                              native(tool, mode, plain, roles, clock, length))
                if count == 7:
                    stream = b''.join(unit(i, count, 'xbr+x96', base, split=True, **args) for i in range(UNITS))
                    split_samples += len(roles) * frames
                check(label + ' auto', native(tool, 'dts-native-auto', stream, roles, base * 2, frames), actual)
                if ffmpeg:
                    low = b''.join(unit(i, count, 'xbr+x96', base, wide=False, **args) for i in range(UNITS))
                    reference = external_decode(ffmpeg, low, roles, base * 2, frames)
                    check(label + ' low XBR', native(tool, 'dts-hra', low, roles, base * 2, frames), reference)
                    check(label + ' LFE', actual, {'LFE': reference['LFE']})
                    fixed += len(roles) * frames
    print(f'XBR + X96: {full} full-band samples exact, {split_samples} alternating rear set samples exact')
    if ffmpeg:
        print(f'XBR + X96: {fixed} fixed samples exact against FFmpeg with low-band XBR')


def high_sets(tool, ffmpeg):
    # Vary X96 partitioning at every AU while retaining prediction history.
    # Switch between paired and split low bands. The second AU reverses
    # the rears within a high-band set that also carries primary signals.
    roles = ('FL', 'FR', 'FC', 'LFE', *LAYOUTS[7][3:])
    frames = 1024 * UNITS
    switched = (((0, 1, 2, 3, 4, 5, 6),), ((0, 1, 2), (3, 4, 5, 6)),
                ((0, 1, 2, 3, 4), (5,), (6,)), ((0, 1), (2, 3, 4), (5,), (6,)))
    full = split_samples = 0
    for rate in (44100, 48000):
        for external in (False, True):
            for layer in ('x96', 'xbr+x96'):
                args = dict(external=external, es=False, prediction=True, wide=False)
                plain = b''.join(unit(i, 7, layer, rate, **args) for i in range(UNITS))
                varied = b''.join(unit(i, 7, layer, rate, high_sets=sets, **args)
                                  for i, sets in enumerate(switched))

                def split_au(i, sets, split=True):
                    # Set numbers follow transmission order. The signal and
                    # its ADPCM history belong to the same speaker throughout.
                    if split and i % 2:
                        order = (*PRIMARY, 6, 5)
                        sets = tuple(tuple(order[ch] for ch in group) for group in sets)
                    return unit(i, 7, layer, rate, high_sets=sets, split=split, **args)

                swapped = b''.join(split_au(i, sets, split=i > 0) for i, sets in enumerate(switched))
                reference = native(tool, 'dts-hra', plain, roles, 2 * rate, frames)
                check('X96 partition', native(tool, 'dts-hra', varied, roles, 2 * rate, frames), reference)
                check('X96 rear order', native(tool, 'dts-hra', swapped, roles, 2 * rate, frames), reference)
                if ffmpeg:
                    independent = external_decode(ffmpeg, varied, roles, 2 * rate, frames)
                    check('X96 partition FFmpeg', reference, independent)
                    # FFmpeg handles a paired XXCH set. Compare its output
                    # with every contiguous X96 partition over split XXCH.
                    for cuts in range(4):
                        for boundary in combinations(range(1, 7), cuts):
                            partition = tuple(tuple(range(a, b)) for a, b in zip((0, *boundary), (*boundary, 7)))
                            stream = b''.join(split_au(i, partition) for i in range(UNITS))
                            actual = native(tool, 'dts-hra', stream, roles, 2 * rate, frames)
                            check(f'X96 boundaries {boundary}', actual, independent)
                            split_samples += len(roles) * frames
                full += len(roles) * frames
    print(f'X96 1-4 sets with ADPCM: {full} samples exact per partition sequence')
    if ffmpeg:
        print(f'X96 over split XXCH: {split_samples} samples exact vs FFmpeg paired XXCH')


def high_joins(tool, ffmpeg):
    # Channel 5 copies band 32. The directly encoded controls use the
    # source pulse in that channel, keeping all low-band signals unchanged.
    frames = 1024 * UNITS
    full, local = 0, 0
    for count in (5, 6, 7):
        roles = ('FL', 'FR', 'FC', 'LFE', *LAYOUTS[count][3:])
        rear = (tuple(range(5, count)),) if count > 5 else ()

        def stream(main):
            return b''.join(unit(i, count, 'x96', 48000, external=True, es=False,
                                 high_sets=(*main, *rear)) for i in range(UNITS))

        refs = [native(tool, 'dts-hra', stream(((*PRIMARY[:4], src),)), roles, 96000, frames)
                for src in range(4)]
        for boundary in range(1, 5):
            for code in range(1, 6 - boundary):
                coded = stream((PRIMARY[:boundary], (*PRIMARY[boundary:4], Join96(code))))
                source = boundary + code - 2
                label = f'{count} channels, split after {boundary}, JOINX96={code}'
                check(label, native(tool, 'dts-hra', coded, roles, 96000, frames, 'dca'), refs[source])
                check(label, native(tool, 'dts', coded, roles, 96000, frames), refs[source])
                if ffmpeg:
                    check(label, external_decode(ffmpeg, coded, roles, 96000, frames), refs[source])
                full += len(roles) * frames
                if source < 3:
                    check(label, native(tool, 'dts-hra', coded, roles, 96000, frames, 'local'), refs[source + 1])
                    local += len(roles) * frames
    print(f'X96 split primary joins: {full} DCA and {local} set-local samples exact')


def embed_xxch(primary, layer):
    core = bytearray(primary)
    size = len(core) + len(layer) - 1
    core[5:8] = ((core[5] & 0xfc) << 16 | size << 4 | (core[7] & 15)).to_bytes(3, 'big')
    core[10] |= 0xd0
    return bytes(core) + layer


FRONT = (0, 1, 2)  # C, L, R
SURROUNDS = (3, 4, 5, 6)  # Lsr, Rsr, Lss, Rss in ascending mask order
PARTITIONS = ((SURROUNDS,), ((3, 5), (4, 6)), ((6,), (3, 5), (4,)), ((5,), (4,), (6,), (3,)))


def surround_unit(i, sets, layer, external):
    # Every source contributes to L with gain +1 or -1. Each later
    # set also contributes to the preceding set's last channel.
    data = []
    prev = 0
    for channels in sets:
        n = len(channels)
        mask = sum(1 << (ch + 4) for ch in channels)
        header = bits((3, n - 1), (5, mask >> 6), (2, 3), (6, 61))
        header += bits((11, 2 | prev)) * n
        for ch in channels:
            header += bits((7, 125 if ch % 2 else 61)) + bits((7, 125)) * bool(prev)
        data.append(set_header(header + coding(n)) + byte_pack(low(channels, i)))
        prev = 1 << (channels[-1] + 4)
    rear = xxch_frame(data, 11, 0x27)
    core = core_frame(i, FRONT, 5, sum_front=i % 2)
    if not external:
        core, rear = embed_xxch(core, rear), b''
    order = FRONT + sum(sets, ())
    high = x96((order[:4], order[4:]), i, False) if 'x96' in layer else b''
    corrected = (FRONT,) if external else (order[:5], order[5:])
    residual = xbr(corrected, i, (1, 32, 63) if high else (1,)) if 'xbr' in layer else b''
    return components(core, 1 if external else 3, 8, 48000, 0x84b, residual, rear, high)


def surround_sets(tool, ffmpeg):
    # Different XXCH, XBR and X96 partitions. Construct each expected
    # speaker as a separate mono stream, including the SUMF transitions.
    roles = ('FL', 'FR', 'FC', 'LFE', 'Lss', 'Rss', 'Lsr', 'Rsr')
    coded = ('FC', 'FL', 'FR', 'Lsr', 'Rsr', 'Lss', 'Rss')
    samples = 0
    for factor in (1, 2):
        frames = 512 * factor * UNITS
        rate = 48000 * factor
        layer = 'x96' if factor == 2 else 'xbr'
        base = b''.join(unit(i, 5, layer, 48000, external=True, es=False) for i in range(UNITS))
        bass_roles = (*roles[:4], 'Ls', 'Rs')
        bass = (external_decode(ffmpeg, base, bass_roles, rate, frames) if ffmpeg else
                native(tool, 'dts-hra', base, bass_roles, rate, frames))
        for layer in (('x96', 'xbr+x96') if factor == 2 else ('none', 'xbr')):
            mono_pcm = [mono(tool, ch, layer, ffmpeg, sum_front=ch in (1, 2)) for ch in range(7)]
            for external in (False, True):
                ref = dict(zip(coded, mono_pcm))
                if external and 'xbr' in layer:
                    for ch in SURROUNDS:
                        ref[coded[ch]] = mono(tool, ch, 'x96' if factor == 2 else 'none', ffmpeg)
                ref['LFE'] = bass['LFE']
                ref['FL'] = tuple(l - rl + rr - sl + sr for l, rl, rr, sl, sr in
                                  zip(*(ref[k] for k in ('FL', 'Lsr', 'Rsr', 'Lss', 'Rss'))))
                ref = {k: list(v) for k, v in ref.items()}
                width = frames // UNITS
                for i, groups in enumerate(PARTITIONS):
                    for earlier, later in zip(groups, groups[1:]):
                        target = ref[coded[earlier[-1]]]
                        for j in range(i * width, (i + 1) * width):
                            target[j] -= sum(ref[coded[ch]][j] for ch in later)
                ref = {k: tuple(v) for k, v in ref.items()}
                stream = b''.join(surround_unit(i, groups, layer, external) for i, groups in enumerate(PARTITIONS))
                check(f'XXCH sets {layer}, external={external}',
                      native(tool, 'dts-hra', stream, roles, rate, frames), ref)
                samples += len(roles) * frames
    print(f'XXCH 1-4 sets with SUMF and inverse mix: {samples} samples exact')


def predicted_mono(i, ch, doubled):
    high = x96(((ch,),), i, True, True) if doubled else b''
    return core_frame(i, (ch,), 0, tail=high, ext_id=2 if doubled else 0, prediction=True, lfe=False)


def predicted_sets(tool, ffmpeg):
    # One mono Core plus seven XXCH channels fills all eight predictor
    # slots. Both bands 0 and 32 use a four-tap predictor in subframe 0.
    coded = ('FC', 'BC', 'Lsr', 'Rsr', 'Lss', 'Rss', 'FLC', 'FRC')
    roles = ('FC', 'BC', 'Lss', 'Rss', 'Lsr', 'Rsr', 'FLC', 'FRC')
    partitions = (((1, 2, 3, 4, 5, 6, 7),), ((1, 3, 5, 7), (2, 4, 6)),
                  ((6, 7), (3, 5), (1, 2, 4)), ((7,), (2, 4, 6), (1, 3), (5,)))
    samples = 0
    for doubled in (False, True):
        rate, frames = (96000, 1024 * UNITS) if doubled else (48000, 512 * UNITS)
        ref = {}
        for ch, role in enumerate(coded):
            control = b''.join(predicted_mono(i, ch, doubled) for i in range(UNITS))
            ref[role] = decode_mono(tool, control, doubled, ffmpeg)
        stream = bytearray()
        for i, groups in enumerate(partitions):
            data = []
            for channels in groups:
                mask = sum(1 << (ch - 1) for ch in channels)
                head = bits((3, len(channels) - 1), (7, mask), (1, 0))
                audio = low(channels, i, prediction=True)
                data.append(set_header(head + coding(len(channels))) + byte_pack(audio))
            core = embed_xxch(predicted_mono(i, 0, False), xxch_frame(data, 13, 1))
            high = x96(((0,) + sum(groups, ()),), i, False, True) if doubled else b''
            stream += components(core, 3, 8, 48000, 0xa51, b'', b'', high)
        check('XXCH ADPCM', native(tool, 'dts-native-auto', stream, roles, rate, frames), ref)
        samples += frames * len(roles)
    print(f'XXCH eight predicted channels: {samples} samples exact')


# Table 6-22 bit numbers. LFE1 is separate from the subband planes.
SPEAKERS = ('FC', 'FL', 'FR', 'Ls', 'Rs', 'LFE', 'BC', 'Lsr', 'Rsr', 'Lss', 'Rss', 'FLC', 'FRC',
            'TFL', 'TFC', 'TFR', 'LFE2', 'WL', 'WR', 'TC', 'TML', 'TMR', 'TBC', 'TBL', 'TBR')
PLAYBACK = (1, 2, 0, 5, 3, 4, 6, 9, 10, 7, 8, 11, 12, 13, 15, 14, 19, 23, 24, 22, 16, 17, 18, 20, 21)
# Core speaker mask, ExSS speaker groups and the additional feeds.
WIDE = {
    12: (0x627, 0x886b, (7, 8, 13, 15, 23, 24)),
    16: (0x627, 0xac6b, (7, 8, 13, 15, 17, 18, 20, 21, 23, 24)),
    25: (0x03f, 0xffff, tuple(range(6, 25))),
}


def wide_groups(extra, i):
    if not i:
        return [extra[j:j + 8] for j in range(0, len(extra), 8)]
    # Interleave positions in different sets. Put singletons last so
    # every local JOINX has exactly one possible source of band 2.
    n = min(4, (len(extra) + 7) // 8 + i)
    return [extra[j::n] for j in range(n)]


def wide_set(group, target, i):
    # The last channel in each multi-channel set takes band 2 from
    # the first with unity gain. Fold the last signal into an earlier feed.
    n = len(group)
    join = int(n > 1)
    direct = n - join
    mask = sum(1 << ch for ch in group)
    header = bits((3, n - 1), (19, mask >> 6), (2, 3), (6, 61))
    header += '0' * (25 * (n - 1)) + bits((25, 1 << target), (7, 125))
    for start in (1, 2):
        header += bits((5, start)) * direct + bits((5, start - 1)) * join
    header += '000' * direct + '001' * join + '00' * n + '101' * n + '110' * n + '1' * (24 * n)
    audio = ''
    for g in (2 * i, 2 * i + 1):
        total = 3 * n - join
        audio += '0' * total + '00010' * total + '101110' * total + '101000000' * join
        for j, ch in enumerate(group):
            for b in range(3 if j < direct else 2):
                audio += block(pulse(ch, g, b))
        audio += '1' * 16
    return set_header(header) + byte_pack(audio)


def wide_unit(count, i, doubled):
    primary, groups, extra = WIDE[count]
    sets = wide_groups(extra, i)
    data = [wide_set(group, sets[j - 1][-1] if j else 1, i) for j, group in enumerate(sets)]
    rear = xxch_frame(data, 25, primary)
    core = core_frame(i, PRIMARY, 9, sum_front=i % 2, sum_surround=i // 2)
    wire = PRIMARY + sum(sets, ())
    high = x96([wire[j:j + 8] for j in range(0, len(wire), 8)], i, False) if doubled else b''
    residual = xbr((PRIMARY,), i, (1, 32, 63) if doubled else (1,))
    return components(core, 1, count, 48000, groups, residual, rear, high)


def wide_speakers(tool, ffmpeg):
    # Encode each result separately, including the subband butterflies.
    # Undo the unit-gain folds in PCM after continuous synthesis.
    samples = 0
    for doubled in (False, True):
        width, rate = (1024, 96000) if doubled else (512, 48000)
        frames = width * UNITS
        layer = 'x96' if doubled else 'xbr'
        baseline = b''.join(unit(i, 5, layer, 48000, external=True, es=False) for i in range(UNITS))
        roles = ('FL', 'FR', 'FC', 'LFE', 'Ls', 'Rs')
        bass = (external_decode(ffmpeg, baseline, roles, rate, frames) if ffmpeg else
                native(tool, 'dts-hra', baseline, roles, rate, frames))['LFE']
        main = [mono(tool, ch, 'xbr+x96' if doubled else 'xbr', ffmpeg, sum_front=ch in (1, 2),
                     sum_surround=ch in (3, 4)) for ch in PRIMARY]
        for count, (primary, _, extra) in WIDE.items():
            groups = [wide_groups(extra, i) for i in range(UNITS)]
            ref = dict(zip((0, 1, 2, 9, 10) if primary == 0x627 else PRIMARY, main))
            ref[5] = bass
            for ch in extra:
                source = [next(g[0] if ch == g[-1] else ch for g in sets if ch in g) for sets in groups]
                ref[ch] = mono(tool, ch, 'x96' if doubled else 'none', ffmpeg, band2=source)
            ref = {ch: list(plane) for ch, plane in ref.items()}
            for i, sets in enumerate(groups):
                for target, group in zip([1] + [s[-1] for s in sets[:-1]], sets):
                    for t in range(i * width, (i + 1) * width):
                        ref[target][t] -= ref[group[-1]][t]
            expected = {SPEAKERS[ch]: tuple(ref[ch]) for ch in PLAYBACK if ch in ref}
            if len(set(expected.values())) != count or not all(map(any, expected.values())):
                raise AssertionError('wide reference contains duplicate or silent channels')
            stream = b''.join(wide_unit(count, i, doubled) for i in range(UNITS))
            actual = native(tool, 'dts-native-auto', stream, tuple(expected), rate, frames)
            check(f'{rate} Hz {count} speakers', actual, expected)
            samples += count * frames
    print(f'External XXCH 12, 16 and 25 speakers with SUMF/SUMS and JOINX: {samples} samples exact')


def second_lfe(tool, monos, ffmpeg):
    # Tables 6-22 and 7-10. The additional subband signal is labelled
    # LFE2 in a 17-bit XXCH mask, and folded into the decimated Core LFE.
    roles = ('FL', 'FR', 'FC', 'LFE', 'Ls', 'Rs', 'LFE2')
    inside, outside, bases = [], [], []
    for i in range(UNITS):
        primary = unit(i, 5, 'none', 48000, external=True, es=False)
        head = bits((3, 0), (11, 0x400), (2, 3), (6, 61), (17, 0x20), (7, 125))
        group = set_header(head + coding(1)) + byte_pack(low((5,), i))
        layer = xxch_frame([group], 17, 0x3f)
        layer += bytes(-len(layer) % 4)
        inside.append(embed_xxch(primary, layer))
        desc = bits((3, 0), (5, 23), (4, 12), (8, 6), (4, 9), (2, 3),
                    (16, 0x100f), (7, 0), (12, 0x41), (14, len(layer) - 1))
        outside.append(primary + multiplex([(desc, layer)], order=[0], masks=[1], links=[0]))
        bases.append(unit(i, 5, 'xbr', 48000, external=True, es=False))

    frames = 512 * UNITS
    # XBR changes the primary bands and preserves the same HRA LFE filter.
    bass = native(tool, 'dts-hra', b''.join(bases), roles[:-1], 48000, frames)['LFE']
    ref = {role: monos[ch, 'none'] for ch, role in enumerate(LAYOUTS[5])}
    ref['LFE2'] = monos[5, 'none']
    ref['LFE'] = tuple(a - b for a, b in zip(bass, ref['LFE2']))
    for carrier in (inside, outside):
        stream = b''.join(carrier)
        decoded = native(tool, 'dts-hra', stream, roles, 48000, frames)
        check('XXCH LFE2', decoded, ref)
        if ffmpeg:
            # Default WAVE mapping merges the two LFE positions. Coded
            # order preserves both, in ascending Table 6-22 bit order.
            raw = subprocess.check_output([ffmpeg, '-nostdin', '-v', 'error', '-xerror', '-flags', '+bitexact',
                                           '-channel_order', 'coded', '-f', 'dts', '-i', '-', '-f', 'f32le', '-'],
                                          input=stream)
            check('XXCH LFE2 FFmpeg', decoded, planes(raw, (*LAYOUTS[5], 'LFE', 'LFE2'), frames))
    print(f'XXCH LFE2 with inverse mix: {2 * frames * len(roles)} samples exact')


def verify(tool, ffmpeg):
    # The symbols and the Core filter bank are independent of the clock.
    monos = {(ch, layer): mono(tool, ch, layer) for ch in range(7) for layer in ('none', 'xbr', 'x96')}
    second_lfe(tool, monos, ffmpeg)
    full, fixed, filtered, peak, split_samples = 0, 0, 0, 0, 0
    for rate in SFREQ:
        for construction, (count, layer, external, mode) in CONSTRUCTIONS.items():
            if layer == 'x96' and rate not in (44100, 48000):
                continue
            if rate == 11025 and (external or layer != 'none'):  # No Table 7-9 asset rate code.
                continue
            factor = 2 if layer == 'x96' else 1
            frames = 512 * factor * UNITS
            coded = LAYOUTS[count]
            roles = ('FL', 'FR', 'FC', 'LFE', *coded[3:])
            for es in ((True, False) if count == 6 else (False,)):
                label = f'{rate} Hz construction {construction}, ES={es}'
                stream = b''.join(unit(i, count, layer, rate, external=external, es=es) for i in range(UNITS))
                actual = native(tool, mode, stream, roles, rate * factor, frames)
                if not all(any(ch) for ch in actual.values()) or len(set(actual.values())) != len(roles):
                    raise AssertionError(f'{label}: silent or duplicate channel')
                check(label + ' mono', actual, expected(monos, count, layer, external, es))
                full += count * frames
                if ffmpeg:
                    reference = external_decode(ffmpeg, stream, roles, rate * factor, frames)
                    if mode == 'dts-es':
                        # The native ES FIR follows D.8, unlike the fixed decoder.
                        del reference['LFE']
                        floating = external_decode(ffmpeg, stream, roles, rate * factor, frames, floating=True)
                        error = max(abs(x - y) for x, y in zip(actual['LFE'], floating['LFE']))
                        if not error <= 2:
                            raise AssertionError(f'{label}: ES LFE peak {error:g} Q23')
                        peak = max(peak, error)
                        filtered += frames
                    check(label + ' FFmpeg', actual, reference)
                    fixed += len(reference) * frames
                if count == 7:
                    # FFmpeg 9.1 returns only the compatibility bed for two
                    # XXCH sets. Use the verified single-set PCM instead.
                    split = b''.join(unit(i, count, layer, rate, external=external, es=es, split=True)
                                     for i in range(UNITS))
                    check(label + ' split', native(tool, mode, split, roles, rate * factor, frames), actual)
                    split_samples += len(roles) * frames
                if construction in (10, 11):
                    check(label + ' HRA', native(tool, 'dts-hra', stream, roles, rate * factor, frames), actual)
    print(f'Re-encoded mono and matrices: {full} full-band samples exact')
    print(f'XXCH alternating rear sets vs paired feeds: {split_samples} samples exact')
    if ffmpeg:
        print(f'FFmpeg: {fixed} fixed samples exact, {filtered} floating ES LFE samples, peak {peak:g} Q23')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tool', type=Path)
    parser.add_argument('--ffmpeg', help='add external multichannel reference comparisons')
    args = parser.parse_args()
    verify(args.tool.resolve(), args.ffmpeg)
    combined(args.tool.resolve(), args.ffmpeg)
    surround_sets(args.tool.resolve(), args.ffmpeg)
    predicted_sets(args.tool.resolve(), args.ffmpeg)
    wide_speakers(args.tool.resolve(), args.ffmpeg)
    high_sets(args.tool.resolve(), args.ffmpeg)
    high_joins(args.tool.resolve(), args.ffmpeg)
