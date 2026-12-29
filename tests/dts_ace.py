# SPDX-License-Identifier: Apache-2.0
"""Self-authored DTS-UHD full mixes and an analytic IMDCT reference."""
import argparse
from array import array
from binascii import crc_hqx
import hashlib
from itertools import permutations
import json
import math
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile


N = 1024


def pack(bits):
    size = (len(bits) + 7) // 8
    return int(bits.ljust(size * 8, '0'), 2).to_bytes(size, 'big')


def spectral_prefix(stereo, predicted):
    # Full coding, no LTS, long transform, no hole filling, no Golomb boost.
    bits = '10001'
    # Tables 9-46 and 10-8. Only band zero has a nonzero residual.
    # Mono starts at +9, stereo at +3 and +1. The next frame adds
    # residuals 0 or (-1, -1) to the time predictors.
    channels = 2 if stereo else 1
    if predicted:
        bits += ('001001' if stereo else '01') + '1' * (16 * channels)
    else:
        bits += ('0101011' if stereo else '0100001') + '01' * channels + '1' * (15 * channels)
    bits += '000'  # fixed time-frequency resolution, no conditioning
    bits += '1' if predicted else '11110'  # 16 of 17 bands uncoded
    if stereo:
        bits += ('1' if predicted else '0000') + '101'  # full-frame L/R, equal quotas
    return bits


def spectral(stereo, predicted, pair=0, *, delta='000'):
    bits = spectral_prefix(stereo, predicted)
    bits += '01' + (delta if predicted else '1') + '0000'  # basic curve, no adjustments

    if stereo:
        # Twelve remaining bits. The two left pulses coincide in one
        # bin. Rank them by counting all shapes with earlier pulses.
        # Six remaining bits permit a single right pulse and two late
        # refinement bits, one per channel.
        left = pair if predicted else 3 - pair
        right = 7 - left
        rank = math.comb(9, 2) - math.comb(9 - left, 2)
        bits += f'{rank:05b}{int(predicted)}{right:03b}{int(not predicted)}01'
    else:
        # Four remaining bits. One signed pulse in bin 3, then bin 5.
        bits += '1010' if predicted else '0111'
    assert len(bits) % 8 == 0
    return pack(bits)


def wrap(audio, layout=b'', rate=48000, time_code=None):
    # §6.4. The FTOC covers one presentation and a single ACE chunk.
    if layout:
        length = 11 if time_code is None else 16
        stamp = '0' if time_code is None else f'1{time_code:036b}'
        fields = f'0{length-1:05b}100001' + ('10' if rate == 48000 else '01') + stamp + '00'
        nav = bytes.fromhex('40411bf2') + pack(fields + f'0{len(layout):06b}0010{len(audio):09b}')
        return nav + struct.pack('>H', crc_hqx(nav, 0xffff)) + layout + audio
    return bytes.fromhex('71c442e8') + pack(f'0001010{len(audio):09b}') + audio


def payload_size(size):
    if size < 4:
        return f'1{size:02b}'
    return f'01{size-4:07b}' if size < 132 else f'001{size-132:09b}'


def sync_header(rate, deemphasis, reserved):
    # §9.4.3.1 includes a reserved zero which Table 9-8 omits.
    return ('10' if reserved else '1') + ('0' if deemphasis else '10') + '1' + str(int(rate == 48000))


def frame(payload, stereo, *, sync=True, rate=48000, size_delta=0, compact=False, padding=0, mask=None,
          metadata=None, set_code='0', bandwidth=0, time_code=None, deemphasis=False, reserved=False):
    # Tables 9-7 to 9-21. One stream set.
    marker = str(int(compact))
    ace = (sync_header(rate, deemphasis, reserved) if sync else '0') + marker + str(int(padding > 0))
    ace += '1' if compact else set_code
    if sync:
        ace += ('10' if stereo else '0') + f'{bandwidth:02b}'
    ace += payload_size(len(payload) + size_delta)
    if padding and not compact:
        ace += f'1{padding:07b}'
    audio = pack(ace) + payload
    if padding:
        audio += bytes([128 + padding]) + bytes(padding - 1) if compact else bytes(padding)

    if metadata is not None:
        layout = metadata
    elif mask is not None:
        layout = bytes([1, 0]) + pack('01111' + f'{mask:032b}' + '00')
    else:
        layout = bytes([1, 0, 8 if stereo else 0])
    return wrap(audio, layout if sync else b'', rate, time_code)


def gain_bits(code):
    return '0' if code is None else f'11{code:06b}'


def static_frames(*, compat=False, gains=(None, None)):
    """Five stereo AUs. Each of two inline L&D sets spans a sync and its prediction."""
    # §7.5.2.1 omits the four scale flags in a full mix. Table 7-5
    # compatibility streams may signal their absence with four zeros.
    prefix = '0' + ('0000' if compat else '') + '1'  # AP 0, inline static metadata.
    layout = '000' + '0001'  # Type 0, stereo.
    first = f'{28:06b}11' + '00' + '101010' + '00'  # Medium speech curve 5.
    second = f'{41:06b}01' + '11111' + f'{11482:015b}' + '1'
    second += ''.join(f'{code:06b}' for code in (5, 44, 20, 63, 33, 53))
    second += '100000' + '00'  # Medium curve 0, high default.
    payload = spectral(True, False)
    following = frame(spectral(True, True), True, sync=False)

    def sync(bits, code):
        return frame(payload, True, metadata=b'\x01' + pack(prefix + bits + layout + gain_bits(code)))

    return sync(first, gains[0]), following, sync(second, gains[1]), following, frame(payload, True)


def surround(pairs, predicted, **options):
    streams = [spectral(False, predicted)]
    streams.extend(spectral(True, predicted, i) for i in range(pairs))
    return surround_frame(streams, predicted, **options)


def surround_frame(streams, predicted, *, gain=None, metadata=None, set_code='0', sync=None,
                   stereo_bandwidth=0, rate=48000, deemphasis=False, reserved=False):
    # Configurations 5.1, 7.1 and 5.1.4. The LFE sends index +1 at
    # the decimated rate (8-bit resolution, 0 dB, Rice parameter 7).
    pairs = len(streams) - 1
    lfe = pack('0' * 9 + '111' + '00000010' * 16)
    code, preset = {2: ('1100', 3), 3: ('1101', 5), 4: ('111110', 7)}[pairs]
    # A new set can send its composition in a non-sync frame.
    if sync is None:
        sync = not predicted
    header = (sync_header(rate, deemphasis, reserved) if sync else '0') + '00' + set_code
    if not predicted:
        header += code + '000' + f'{stereo_bandwidth:02b}'
    header += f'{len(lfe):05b}' + ''.join(payload_size(len(s)) for s in streams)
    audio = pack(header) + lfe + b''.join(streams)
    if metadata is None:
        metadata = bytes([1, 0]) + pack(f'0{preset:04b}0' + gain_bits(gain))
    return wrap(audio, metadata if sync else b'', rate)


def lfe_only(mask=8, *, rate=48000, rem_smoothing=(None, None)):
    """Two sync/prediction pairs, with low-rate quantizer indices +1 then -2."""
    # Table 9-17 code 10: one LFE stream with one channel, no mono/stereo.
    header = '1101' + str(int(rate == 48000)) + '000' + '11111110' + '10' + '000'
    units = []
    headers = ((14, 16, '1', 2), (15, 32, '00111', 3))
    for i, (index, width, bandwidth, code) in enumerate(headers):
        # Table 7-36: no sharing bit or input rows. One unsigned stereo
        # destination, extend to supersets, then the Table 5-3 update bits.
        smoothing = rem_smoothing[i]
        metadata = '00' if smoothing is None else '10' + '0000' + f'{2:012b}' + '1' + smoothing
        layout = b'\x01' + pack('00000' + f'{index:04b}{mask:0{width}b}' + metadata)
        payload = pack('0' * 9 + '111' + f'{code:08b}' * 16)
        length = f'{len(payload):05b}'
        units.append(wrap(pack(header + bandwidth + length) + payload, layout, rate))
        units.append(wrap(pack('0000' + length) + payload))
    return tuple(units)


def rem_metadata(smoothing, *, compat=False, loudness=False, second=False):
    # Ordinary 5.1, object gain 54. The five full-band rows feed
    # L/R with a negative centre send on the right. No LFE row.
    prefix = '0' + ('0000' if compat else '')
    prefix += ('1' + f'{28:06b}11' + '000000') if loudness else '0'
    bits = prefix + '00000111' + gain_bits(54) + '0' + ('01' if second else '00')
    bits += '10' + f'{2:012b}' + '0' + '11' + f'0{54:06b}1{54:06b}'
    bits += f'010{60:06b}100{60:06b}' + '0000'
    if second:
        # Extend an unsigned centre-only bus to larger layouts.
        bits += '010' + f'{1:016b}' + '11' + f'{60:06b}' + '0000'
    return b'\x01' + pack(bits + '11' + f'{smoothing:05b}')


def rem_frames(**options):
    start = surround(2, False, metadata=rem_metadata(22, second=True, **options))
    updated = surround(2, False, metadata=rem_metadata(0, **options))
    following = surround(2, True)
    return start, following, updated, following, surround(2, False)


def split_pair(pairs, predicted, *, metadata=None, set_code='0', sync=None):
    """Two mono streams carry a right and left speaker in that order."""
    # Table 9-17 explicit composition, 17 effective bands per stream.
    # The mono pulses use bins 7 and 1, then 2 and 6 with inverted signs.
    head = spectral_prefix(False, predicted) + '01' + ('000' if predicted else '1') + '0000'
    right = pack(head + ('0100' if predicted else '1111'))
    left = pack(head + ('1101' if predicted else '0010'))
    if pairs:
        # LFE, right mono, FC, left mono, then the remaining stereo pairs.
        counts = '10' + '0' + '1101' + {1: '10', 2: '1100', 3: '1101'}[pairs]
        lfe = pack('0' * 9 + '111' + '00000010' * 16)
        streams = [right, spectral(False, predicted), left]
        streams.extend(spectral(True, predicted, i) for i in range(pairs))
    else:
        counts = '0' + '1100' + '0'
        lfe = b''
        streams = [right, left]
    if sync is None:
        sync = not predicted
    header = ('1101100' if sync else '000') + set_code
    if not predicted:
        header += '11111110' + counts + '00000'
    if lfe:
        header += f'{len(lfe):05b}'
    header += ''.join(payload_size(len(s)) for s in streams)
    layout = b'' if not sync else metadata or bytes([1, 0, {0: 1, 1: 3, 2: 5, 3: 7}[pairs] << 3])
    return wrap(pack(header) + lfe + b''.join(streams), layout)


def mixed_groups():
    """8.1 with two mono streams (BC, FC) and three pairs (heights, surrounds, fronts)."""
    # Tables 9-52, 9-65 and 9-69. Each BC packet codes a single band.
    # The four pulse words start at offsets 52, 36, 36 and 44 bits.
    headers = (
        '1110 1 000001 0 001',     # 5, from zero, k=1, quota 4.
        '101 1010 1 1',            # 3, slope 5, one estimated bit, quota 5.
        '110 001 001',             # 4, k=2, zero delta preserves 5.
        '1111 000 001 0001 0 01', # 5, basic, quantize by 4, +1 step.
    )
    lfe = pack('0' * 9 + '111' + '00000010' * 16)
    for i, header in enumerate(headers):
        prefix = spectral_prefix(False, i > 0)
        bc = pack(prefix + header.replace(' ', '') + f'{2 * i + 1:03b}{i % 2}')
        # FC and the three pairs stop after two AUs. Their overlap tails
        # still contribute to AU 2 while BC continues coding pulses.
        others = ([spectral(False, i)] + [spectral(True, i, p) for p in range(3)]
                  if i < 2 else [b'\x40'] * 4)
        streams = [bc, *others]
        # Composition code 8, 17 effective bands in every stream.
        audio = '0000' if i else '11011000' + '11111100' + '00000'
        audio += f'{len(lfe):05b}' + ''.join(payload_size(len(s)) for s in streams)
        layout = b'' if i else b'\x01' + pack('000001110' + f'{0x3f:016b}' + '00')
        yield wrap(pack(audio) + lfe + b''.join(streams), layout)


def reference(tones):
    # Direct IMDCT, one basis function per block. Accumulate complete
    # length-2N windows, then keep the middle N samples per input frame.
    pcm = [0.] * ((len(tones) + 1) * N)
    for block, (index, amplitude) in enumerate(tones):
        for t in range(2 * N):
            phase = math.pi * (t + .5) / N
            window = math.sin(math.pi / 2 * math.sin(phase / 2) ** 2)
            line = math.cos((phase + math.pi / 2) * (index + .5))
            pcm[block * N + t] += window * line * amplitude * math.sqrt(2 / N) / 32768
    return pcm[N // 2:-N // 2]


def expected(stereo, count, pair=0, *, repeat=1):
    # First-band offset 8.85546875, predictive coefficient 614/1024.
    # Late refinement indices (0,1) add (-1/4, +1/4) to the stereo norms.
    offset = 8.85546875
    if stereo:
        initial = [(3 - pair, 2 ** (offset + 2.75)), (4 + pair, -2 ** (offset + 1.25))]
        following = [(pair, -2 ** (offset + math.floor(614 * 2.75) / 1024 - 1.25)),
                     (7 - pair, 2 ** (offset + math.floor(614 * 1.25) / 1024 - .75))]
    else:
        initial = [(3, -2 ** (offset + 9))]
        following = [(5, 2 ** (offset + 614 * 9 / 1024))]
    return [reference([a, b, (0, 0)][:count] * repeat) for a, b in zip(initial, following)]


def inspect(tool, data, *, reject=False, source_order=None):
    with tempfile.TemporaryDirectory() as folder:
        source = Path(folder) / 'in.dtsx'
        source.write_bytes(data)
        order = [] if source_order is None else ['--ace-source-order', source_order]
        result = subprocess.run([tool, 'inspect', 'dts-ace', source, *order], capture_output=True)
    if result.returncode != int(reject):
        raise AssertionError(result)
    if reject:
        return
    reports = list(map(json.loads, result.stdout.splitlines()))
    offset = 0
    for row in reports:
        payload = row['lfe_bytes'] + sum(s['bytes'] for s in row['streams'])
        if (row['offset'] != offset or row['samples'] != N or
                row['audio_bytes'] != row['ace_header_bytes'] + payload + row['padding_bytes']):
            raise AssertionError(row)
        offset += row['bytes']
    if offset != len(data):
        raise AssertionError('incomplete access unit coverage')
    return reports


def decode(tool, data, *, preroll=0, reject=False, prediction=None, refinement=None, partition=None,
           source_order=None, lts=None, masking=None, trace=None, calibration=False):
    with tempfile.TemporaryDirectory() as folder:
        source = Path(folder) / 'in.dtsx'
        target = Path(folder) / 'out.f32le'
        source.write_bytes(data)
        command = [tool, 'decode', 'dts-ace', source, target]
        if calibration:
            command.append('--ace-calibration')
        if trace is not None:
            command.extend(['--ace-trace', trace])
        if masking:
            command.extend(['--ace-masking', masking])
        if prediction:
            command.extend(['--ace-prediction', prediction])
        if lts:
            command.extend(['--ace-lts-flag', lts])
        if refinement:
            command.extend(['--ace-refinement', refinement])
        if partition:
            command.extend(['--ace-partition', partition])
        if source_order is not None:
            command.extend(['--ace-source-order', source_order])
        if preroll:
            command.extend(['--preroll', str(preroll)])
        result = subprocess.run(command, capture_output=True)
        if reject:
            if result.returncode != 1 or target.exists():
                raise AssertionError(f'unexpected result for invalid ACE stream: {result}')
            return
        if result.returncode:
            raise AssertionError(result.stderr)
        pcm = array('f', target.read_bytes())
        if sys.byteorder == 'big':
            pcm.byteswap()
        return json.loads(result.stdout), pcm


def compare(actual, values, channel):
    if len(actual) != len(values) or not all(map(math.isfinite, actual)):
        raise AssertionError(f'invalid PCM in channel {channel}')
    error = max(abs(a - b) for a, b in zip(actual, values))
    if error > 2e-6 * max(map(abs, values)):
        raise AssertionError(f'channel {channel} peak absolute error {error}')


def check_preroll(tool, data, pcm, channels, cuts, **options):
    for cut in cuts:
        info, tail = decode(tool, data, preroll=cut, **options)
        if (info['preroll_units'] != cut or info['frames'] * channels != len(tail) or
                tail.tobytes() != pcm[cut * N * channels:].tobytes()):
            raise AssertionError(f'preroll lost synthesis state at AU {cut}')


def check_tones(tool):
    for stereo in (False, True):
        speakers = ['FL', 'FR'] if stereo else ['FC']
        for rate in (44100, 48000):
            start = frame(spectral(stereo, False), stereo, rate=rate)
            more = frame(spectral(stereo, True), stereo, sync=False)
            quiet = frame(b'\x40', stereo, sync=False)  # coding off, no LTS
            for count, data in enumerate((start, start + more, start + more + quiet), 1):
                info, pcm = decode(tool, data)
                if (info['backend_profile'] != 'native_ace_experimental' or info['sample_rate'] != rate or
                        info['lookahead_samples'] != N or info['access_units'] != count or
                        info['allocation_models'] != [0, min(2, count), 0, 0, 0, 0] or
                        info['estimated_masking_streams'] or info['streams_with_spare_bytes'] or
                        info['speakers'] != speakers or info['frames'] != count * N or
                        info['channels'] != len(speakers) or len(pcm) != count * N * len(speakers)):
                    raise AssertionError(info)
                for ch, values in enumerate(expected(stereo, count)):
                    compare(pcm[ch::len(speakers)], values, ch)
            check_preroll(tool, data, pcm, len(speakers), [1, 2])
            # FTOC clock updates are explicit. A different origin must not
            # change PCM or propagate the sync timestamp to predicted frames.
            stamped = frame(spectral(stereo, False), stereo, rate=rate, time_code=0x876543210)
            report = inspect(tool, stamped + more + quiet)
            if [r.get('time_code') for r in report] != [0x876543210, None, None]:
                raise AssertionError(report)
            if decode(tool, stamped + more + quiet)[1] != pcm:
                raise AssertionError('FTOC timestamp changed ACE synthesis')


def deemphasize(values, count):
    # Table 9-130. Feedback crosses the AU boundary.
    for i in range(1, count):
        values[i] += .85 * values[i - 1]


def check_sync_headers(tool):
    payload = spectral(True, False)
    for rate in (44100, 48000):
        for enabled in (False, True):
            reference_pcm = expected(True, 2)
            if enabled:
                for values in reference_pcm:
                    deemphasize(values, len(values))
            for compact, reserved in ((False, False), (True, False), (False, True)):
                for padding in (0, 3):
                    # ID 2 puts the ordinary header exactly on a byte
                    # boundary with the filter off. The extra bit shifts the payload.
                    first = frame(payload, True, rate=rate, compact=compact, padding=padding,
                                  reserved=reserved, deemphasis=enabled, set_code='1100')
                    more = frame(spectral(True, True), True, sync=False, compact=compact, set_code='1100')
                    info, pcm = decode(tool, first + more)
                    if info['sample_rate'] != rate:
                        raise AssertionError(info)
                    for ch, values in enumerate(reference_pcm):
                        compare(pcm[ch::2], values, ch)

            # Contradict the FTOC while leaving a complete ACE header and payload.
            header = sync_header(48000 if rate == 44100 else 44100, enabled, True)
            audio = pack(header + '0001000' + payload_size(len(payload))) + payload
            inspect(tool, wrap(audio, bytes([1, 0, 8]), rate), reject=True)
            for delta in (-1, 1):
                broken = frame(payload, True, rate=rate, reserved=True, deemphasis=enabled, size_delta=delta)
                decode(tool, broken, reject=True)


def check_static_metadata(tool):
    def profile(index):
        return dict(curve_index=index, curve_code=None, curve_parameters=None,
                    smoothing_codes=None, smoothing_parameters=None)

    def metadata(code, kind, db, low, medium):
        measurement = dict(loudness_code=code, asset_type=1, measurement_type=kind, integrated_loudness=db)
        return [dict(presentation_index=0, packet_count=1, packet_bytes=0, packets_received=1,
                     update=True, reused=False, complete=True, nominal=True, measurement_count=1, offline=None,
                     measurements=[measurement], profiles=[low, profile(medium), profile(None)])]

    explicit = dict(curve_index=15, curve_code=11482, curve_parameters=[10, 4, 8, 5, -5, 8, -25],
                    smoothing_codes=[5, 44, 20, 63, 33, 53], smoothing_parameters=[1, 100, 100, 2000, 10, .01])
    first = metadata(28, 3, -24, profile(None), 5)
    second = metadata(41, 1, -20.5, explicit, 0)
    sync = frame(spectral(True, False), True)
    prediction = frame(spectral(True, True), True, sync=False)
    _, plain = decode(tool, (sync + prediction) * 2 + sync)
    for compat in (False, True):
        data = b''.join(static_frames(compat=compat))
        rows = inspect(tool, data)
        if [row['uhd_static_metadata'] for row in rows] != [first, first, second, second, []]:
            raise AssertionError(rows)
        info, pcm = decode(tool, data)
        if info['speakers'] != ['FL', 'FR'] or pcm.tobytes() != plain.tobytes():
            raise AssertionError('inline metadata changed stereo PCM')
        check_preroll(tool, data, pcm, 2, [1, 3, 4])

        # The same coded stereo tones span a mute, an equal-power
        # attenuation and a return to the default at the last sync.
        data = b''.join(static_frames(compat=compat, gains=(0, 54)))
        rows = inspect(tool, data)
        if [row['object_gain'] for row in rows] != [0, 0, 23170 / 32768, 23170 / 32768, 1]:
            raise AssertionError(rows)
        if decode(tool, data)[1].tobytes() != plain.tobytes():
            raise AssertionError('playback gain changed decoded stereo PCM')

    # A valid FTOC ends the metadata chunk before the 15-bit curve code.
    # The ACE payload must remain inaccessible to the metadata parser.
    short = b'\x01' + pack('01' + f'{28:06b}11' + '11111')
    decode(tool, frame(spectral(True, False), True, metadata=short), reject=True)


def ambiguous_layouts():
    """One AU, coded reference planes and two possible metadata interpretations.

    Each candidate gives the MP4 mask, roles, source order, loudness code and Q15 gain.
    """
    # Explicit 16-bit TBC or a measurement followed by preset 0 (FC).
    mono = frame(spectral(False, False), False, metadata=bytes.fromhex('01 07 20 00 00'))
    yield mono, expected(False, 1), (
        (0x00400000, ['TBC'], ['TBC'], None, 32768),
        (0x00000001, ['FC'], ['FC'], 50, 32768),
    )

    # Two mono streams can be a rear height pair (gain code 60)
    # or a front pair with inline loudness and gain code 56.
    level = 2 ** (8.85546875 + 9)
    pair = split_pair(0, False, metadata=bytes.fromhex('01 07 40 00 3f 00'))
    yield pair, [reference([(7, -level)]), reference([(1, level)])], (
        (0x01800000, ['TBL', 'TBR'], ['TBR', 'TBL'], None, 32768),
        (0x00000006, ['FL', 'FR'], ['FR', 'FL'], 52, 26029),
    )

    # Five distinct mono pulses and two stereo streams. Mask 0x38191
    # has five singletons. In the longer form mask 0x645 splits two pairs.
    prefix = spectral_prefix(False, False) + '0110000'
    signals = [pack(prefix + f'{i:03b}0') for i in range(5)]
    planes = [reference([(i, 2 ** (8.85546875 + 9))]) for i in range(5)]
    for pair in range(2):
        signals.append(spectral(True, False, pair))
        planes.extend(expected(True, 1, pair))
    head = '11011000' + '11111110' + '0' + '111100' + '1100' + '00000'
    audio = pack(head + ''.join(payload_size(len(s)) for s in signals)) + b''.join(signals)
    yield wrap(audio, bytes.fromhex('01 07 80 01 c0 c8 a0')), planes, (
        (0x0f884041, 'FC BC TFC TC TBL TBR BFC BFL BFR'.split(), 'FC BC TFC TC BFC TBL TBR BFL BFR'.split(), None, 32768),
        (0x00061999, 'FC Ls Rs Lsr Rsr FLC FRC WL WR'.split(), 'Rs Rsr FC Lsr Ls WL WR FLC FRC'.split(), 56, 32768),
    )


def check_ambiguous_layouts(tool):
    for data, planes, candidates in ambiguous_layouts():
        inspect(tool, data, reject=True)
        decode(tool, data, reject=True)
        for _, declared, order, _, _ in candidates:
            info, pcm = decode(tool, data, source_order=','.join(order))
            if (info['binding'] != 'external' or info['speakers'] != declared
                    or info['declared_speakers'] != declared or info['coded_speakers'] != order):
                raise AssertionError(info)
            for i, role in enumerate(declared):
                compare(pcm[i::len(order)], planes[order.index(role)], role)
            decode(tool, data, source_order=','.join(['FL', *order[1:]]), reject=True)

    # Each pair of headers is syntactically valid. The chosen layout
    # determines which gain or representation the decoder must evaluate.
    level = 2 ** (8.85546875 + 9)
    for header, left, right, unsupported in (
            ('01 07 00 02 20', 'Ls', 'Rs', 'FR,FL'),     # Longer form carries 2D matrix stereo.
            ('01 07 40 00 3f 80', 'FL', 'FR', 'TBR,TBL')):  # 62 (short) and 60 (long).
        data = split_pair(0, False, metadata=bytes.fromhex(header))
        inspect(tool, data, reject=True)
        decode(tool, data, reject=True)
        decode(tool, data, source_order=unsupported, reject=True)
        info, pcm = decode(tool, data, source_order=f'{right},{left}')
        if info['speakers'] != [left, right] or info['binding'] != 'external':
            raise AssertionError(info)
        compare(pcm[::2], reference([(1, level)]), left)
        compare(pcm[1::2], reference([(7, -level)]), right)


def check_prediction(tool):
    # In a one-band signal the slope only changes the header. A three-bit
    # unary symbol leaves exactly the same bits for the spectral pulses.
    start = frame(spectral(True, False), True)
    more = frame(spectral(True, True, delta='001'), True, sync=False)
    info, pcm = decode(tool, start + more, prediction='unary21')
    if info['allocation_prediction'] != 'unary21' or info['over_budget_streams']:
        raise AssertionError(info)
    for ch, values in enumerate(expected(True, 2)):
        compare(pcm[ch::2], values, ch)

    # The only coded band and both refinement passes saturate at bit 204.
    # The trace includes a four-bit suffix, the byte counters exclude it.
    signals = []
    for extra, bit in ((41, 0), (41, 1), (20, 1)):
        stream = spectral(False, False) + bytes(extra - 1) + bytes([bit])
        data = frame(stream, False)
        info, pcm = decode(tool, data)
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / 'tail.jsonl'
            if decode(tool, data, trace=path) != (info, pcm):
                raise AssertionError('ACE tracing changed spare-bit statistics or PCM')
            row = json.loads(path.read_bytes())
        spare = 8 * len(stream) - 204
        if (info['streams_with_spare_bytes'] != int(spare >= 8) or info['max_spare_bits'] != spare
                or info['nonzero_spare_streams'] != int(spare >= 8 and bit)
                or row['spare_nonzero'] is not bool(bit)
                or row['payload_bits'] != 8 * len(stream) or row['marks'][-1] != 204):
            raise AssertionError((info, row))
        signals.append(pcm)
    if not signals[0] == signals[1] == signals[2]:
        raise AssertionError('unused payload tail influenced synthesis')


def check_lts_flag(tool):
    # A tone seeds the predictor, followed by two frames with no new
    # spectrum. The first sets lag 1022 and filter 28. The next frame
    # repeats the lag, then either keeps or replaces the coefficients.
    def predict(bits):
        return frame(pack('011' + bits), False, sync=False)

    prefix = frame(spectral(False, False), False) + predict('1' * 10 + '11111')
    for command, repeat, change in ((None, '1', '0'), ('reuse', '1', '0'), ('change', '0', '1')):
        def signal(command_bits, expected_filter):
            data = prefix + predict('00001' + command_bits)
            with tempfile.TemporaryDirectory() as folder:
                path = Path(folder) / 'lts.jsonl'
                info, pcm = decode(tool, data, lts=command, trace=path)
                last = json.loads(path.read_bytes().splitlines()[-1])
            if (info['lts_flag'] != (command or 'reuse') or info['frames'] != 3 * N
                    or last['lts_flag'] != int(command_bits[0])
                    or last['lts_filter'] != expected_filter):
                raise AssertionError((info, last))
            _, warm = decode(tool, data, lts=command, preroll=2)
            if warm != pcm[2*N:]:
                raise AssertionError('preroll lost filter memory')
            return warm

        held = signal(repeat, 28)
        if held != signal(change + '11111', 28) or max(map(abs, held[102:])) < .1:
            raise AssertionError('LTS reuse differs from explicitly repeating filter 28')
        # After the 102-sample transition, filter zero must be silent.
        cleared = signal(change + '0000', 0)
        if any(cleared[102:]) or not any(cleared[:102]):
            raise AssertionError('LTS change did not select filter zero')


def check_lts_sync_history(tool):
    # A one-frame tone, then coding-off frames whose PCM is the LTS
    # prediction alone. Lag 200 with filter 24 starts in a predicted frame
    # and repeats with the reuse flag. AU 3 is a sync frame with absolute
    # lag 150 and filter 16, also repeated. Tables 9-38 and 9-122 run the
    # synthesis on the previous frame without a sync condition, so the
    # sync frame predicts from the samples before it.
    def silent(lts, sync=False, set_code='0'):
        return frame(pack('01' + lts), False, sync=sync, set_code=set_code)

    head = frame(spectral(False, False), False) + silent('1' + '0011001001' + '11011')
    head += silent('1000011')
    data = head + silent('1' + '0010010111' + '10011', sync=True) + silent('1000011')
    data += b''.join(silent('0') for _ in range(3))
    with tempfile.TemporaryDirectory() as folder:
        path = Path(folder) / 'trace.jsonl'
        info, pcm = decode(tool, data, trace=path)
        rows = list(map(json.loads, path.read_bytes().splitlines()))
    if ([(r['sync'], r['lts_lag'], r['lts_filter'], r['lts_flag']) for r in rows] !=
            [(True, 0, None, None), (False, 200, 24, None), (False, 200, 24, 1), (True, 150, 16, None),
             (False, 150, 16, 1)] + [(False, 0, None, None)] * 3
            or [r['lts_marks'] for r in rows[1:4]] != [[2, 18], [2, 9], [2, 18]]
            or info['frames'] != 8 * N):
        raise AssertionError(rows)
    _, cut = decode(tool, data[len(head):])
    _, warm = decode(tool, data, preroll=3)
    if (warm != pcm[3*N:] or any(cut) or not all(any(pcm[k*N:(k+1)*N]) for k in range(3, 6))
            or cut[3*N:] != pcm[6*N:]):
        raise AssertionError('LTS history across the sync frame')
    # The same absolute predictor in a different set has no input history.
    changed = silent('1' + '0010010111' + '10011', sync=True, set_code='10')
    changed += silent('1000011', set_code='10')
    _, switched = decode(tool, head + changed)
    if switched[:3*N] != decode(tool, head)[1] or any(switched[3*N:]):
        raise AssertionError('LTS prediction crossed a stream set boundary')


def refinement_header():
    # Equal primary residuals (+3,+3) and a 14-bit first band. The per-bin
    # estimate (-4 + 12) / 16 rounds to one bit per side. Unequal indices
    # in both passes give corrections of -3/8 and +3/8.
    start = '10001' + 2 * '0101' + 2 * '01' + '1' * 30 + '000' + '11110' + '0000' + '101'
    start += '01' + '000001' + '0000'  # Basic model, slope 5.
    return start


def refinement_payloads(pair, mode='per-bin-tail'):
    start = refinement_header()
    follow = spectral_prefix(True, True) + '01' + '1' + '0000'  # unary21, zero slope change.
    held = spectral_prefix(True, True) + '110' + '01' + '01'  # Model 4, k=1, zero delta.
    suffix = '01' * 16 if mode == 'per-bin-tail' else ''
    # Two positive pulses coincide at left bin p, one negative pulse at right bin 7-p.
    rank = math.comb(9, 2) - math.comb(9 - pair, 2)
    bits = '01' + suffix + f'{rank:05b}0{7 - pair:03b}1' + '01'
    return tuple(pack(header + bits) for header in (start, follow, held))


def refinement_units(rate=48000, mode='per-bin-tail'):
    return tuple(frame(payload, True, rate=rate, sync=i == 0)
                 for i, payload in enumerate(refinement_payloads(0, mode)))


def refinement_reference(ch, pair=0, *, tail=False):
    delta = (-.375, .375)[ch]
    levels = [3 + delta]
    for _ in range(2):
        levels.append(math.floor(614 * levels[-1]) / 1024 - 1 + delta)
    tones = [((7 - pair) if ch else pair, (-1)**ch * 2**(8.85546875 + v)) for v in levels]
    return reference(tones + ([(0, 0)] if tail else []))


def check_refinement(tool):
    for mode in ('per-bin', 'per-bin-tail'):
        for rate in (44100, 48000):
            data = b''.join(refinement_units(rate, mode))
            info, pcm = decode(tool, data, prediction='unary21', refinement=mode)
            if (info['first_refinement'] != mode or info['over_budget_streams'] or info['max_spare_bits']
                    or info['allocation_models'] != [0, 2, 0, 0, 1, 0]):
                raise AssertionError(info)
            for ch in range(2):
                compare(pcm[ch::2], refinement_reference(ch), ch)
            check_preroll(tool, data, pcm, 2, [1, 2], prediction='unary21', refinement=mode)

    start = refinement_header()
    short = frame(pack(start + '0' * 14), True)
    # The same AU cannot supply 32 suffix bits. A decoding error after
    # valid audio must also remove the partially written output.
    full = frame(pack(start + '0' * 46), True)
    decode(tool, full + full + short, refinement='per-bin-tail', reject=True)
    default, pcm = decode(tool, short)
    if default['first_refinement'] != 'per-band' or decode(tool, short, refinement='per-band') != (default, pcm):
        raise AssertionError('explicit per-band differs from the default')


def check_single_side_refinement(tool):
    # A 19-band stereo stream codes only L, then only R. Table 9-69,
    # model 5 from zero with unit step and k=0, sends direct unary quotas.
    def sequence(rate, quotas, residuals, shapes):
        allocation = '11101' + '0' * 9 + ''.join('0' * q + '1' for q in quotas)
        units = []
        for side in ('001', '000'):
            for pred in (0, 1):
                bits = side + '0001'  # no LTS, long window, no SHF or boost
                bits += residuals[pred] + ('1' * 18 if pred else '01' + '1' * 17)
                bits += '000' + ('11' if pred else '00000000')  # fixed blocks, all coded, no MS-mono
                payload = pack(bits + allocation + shapes[pred])
                units.append(frame(payload, True, sync=not pred, rate=rate, bandwidth=1))
        return b''.join(units)

    def check(data, tones, mode):
        _, pcm = decode(tool, data, refinement=mode)
        silence = [(0, 0)] * 2
        compare(pcm[::2], reference(tones + silence), 0)
        compare(pcm[1::2], reference(silence + tones), 1)
        return pcm

    # Table 9-70 caps the high band's refinement at floor(quota/2).
    # Only the active channel carries that index. The next four bits
    # are a negative pulse in bin 3 or a positive pulse in bin 5.
    for band, quota in ((16, 1), (17, 0), (17, 1), (17, 2), (18, 1)):
        quotas = [4] + [0] * 18
        quotas[band] = quota
        index = '1' if quota == 2 else ''
        # +7 or +9 at sync, +5 in prediction. Late zero bits lower the
        # first norm by 1/4 except when the pulse ends the payload.
        residuals = ('010001' if quota == 2 else '0100001', '100001')
        first = (7 if quota == 2 else 9) - .25
        second = math.floor(614 * first) / 1024 + 5 - (0 if quota == 2 else .25)
        tones = [(3, -2**(8.85546875 + first)), (5, 2**(8.85546875 + second))]
        for rate in (44100, 48000):
            data = sequence(rate, quotas, residuals, (index + '0111', index + '1010'))
            for mode in ('per-band', 'per-bin', 'per-bin-tail'):
                check(data, tones, mode)

    # A single coarse bit belongs to band 18. Band 17 draws two bits
    # from the running balance. Its one pulse needs all eight remaining
    # bits at sync (last of 80 indices, then sign). Using a second
    # refinement bit leaves no room for that pulse.
    for rate, line in ((44100, 447), (48000, 415)):
        data = sequence(rate, [0] * 17 + [1, 4], ('0101', '01'), ('011111111', '011111110'))
        # Band 0's +3 residual contributes 3*947 in Q10 to band 17.
        # The next AU predicts half of that, rounded down.
        tones = [(line, -2**(7.7236328125 + 2841/1024)), (line, 2**(7.7236328125 + 1420/1024))]
        pcm = check(data, tones, 'per-band')
        check_preroll(tool, data, pcm, 2, [1, 2, 3])


def partition_payload(centre, *, tail=False):
    # One 8-bin mono band. A 64-bit budget saturates its basic curve at
    # 63. Seven refinement bits leave 57 including the running balance.
    prefix = spectral_prefix(False, False) + '01' + '00001' + '0000'
    # Q=256 and index 128 for all three splits. The root gives 25 and
    # 24 bits to its halves. Both exceed the low-resolution maximum 23.
    # Leaf quotas 9,8,8,8 give 127,63,63,63 pulses. Each rank is zero.
    # Initial refinement 64 of 128, late refinement 1 of 2. The rest
    # refines inactive bands. The four leaves each have gain 1/2.
    shape = centre + centre + '00000000' + '0000001' + centre + '0000001' + '0000000'
    return pack(prefix + '1000000' + ('0' * 16 if tail else '') + shape + '1000')


def partition_reference(lead=0):
    amplitude = 2**(8.85546875 + 9 + 3/512) / 2
    lines = [reference([(0, 0)] * lead + [(index, sign * amplitude)])
             for index, sign in ((0, 1), (2, -1), (4, -1), (6, 1))]
    return list(map(sum, zip(*lines)))


def check_partition(tool):
    def encoded(centre, rate):
        return frame(partition_payload(centre), False, rate=rate)

    expected = partition_reference()
    for rate in (44100, 48000):
        data = encoded('10000000', rate)
        info, pcm = decode(tool, data, partition='component')
        compare(pcm, expected, 0)
        # All three equal-energy splits use rank zero in centered order.
        summary, reordered = decode(tool, encoded('00000000', rate), partition='centered')
        if summary['vector_partition'] != 'centered' or reordered != pcm:
            raise AssertionError('centered ranks changed the four spectral lines')
        # This single-block long-window band uses centered order at every node.
        summary, slot = decode(tool, encoded('00000000', rate), partition='slot')
        if summary['vector_partition'] != 'slot' or slot != pcm:
            raise AssertionError('slot ranks differ from centered ranks in a single-block long-window band')
        default, other = decode(tool, data)
        if (info['vector_partition'] != 'component' or default['vector_partition'] != 'joint'
                or pcm == other or decode(tool, data, partition='joint') != (default, other)):
            raise AssertionError('unexpected ACE partition selection')


def check_partition_width(tool):
    # Table 10-5 gives 16 bins for bands 6..10 at 44.1 kHz, with
    # log_band_size values 3,4,4,5,5. At 48 kHz all three 16-bin
    # bands use 4. Model 5 isolates VQ from masking and prediction.
    offsets = (7.423828125, 7.396484375, 7.880859375, 7.7509765625, 7.640625)

    def encode(band, stereo, log_size):
        channels = 2 if stereo else 1
        primary = '10001' + '001' * channels + '01' * channels + '1' * (15 * channels)
        # All but the last coded band have zero quota. Direct model 5,
        # shift 0, k=0 in an alphabet of 137 (mono) or 289 (stereo).
        quota = 12 if stereo else 47
        fields = '000' + f'{16 - band:04b}' + ('000011' if stereo else '')
        fields += '11101' + '0' * (8 if stereo else 7) + '1' * band + '0' * quota + '1'
        # Choose the final uncoded residual to make the exact budget
        # fit a byte boundary, with no balance reaching earlier bands.
        pad = (-len(primary + fields) - quota) % 8
        header = primary[:-1] + '0' * pad + '1' + fields
        if stereo:
            # Table 9-95 gives Q=2,4,6. Codes 0,01,011 leave 11,10,9
            # bits for side only. The 136 shapes at K=2 need up to
            # 10 bits including signs. Nine bits reduce K to one.
            return pack(header + '011111100101')
        # Two coarse bits, then 45 VQ bits. Q=12,16,22. Midpoint
        # indices 6,8,11 leave 41,41,40 bits. The first rank is zero
        # (15,15,14 bits), sign negative. Two bits transfer to the
        # second half, which spends 17 bits on rank zero and sign.
        midpoint = {3: '1001', 4: '1000', 5: '10100'}[log_size]
        return pack(header + '10' + midpoint.ljust(19, '0') + '1' + '0' * 25)

    for rate, start, base, logs in ((44100, 6, 48, (3, 4, 4, 5, 5)), (48000, 8, 64, (4, 4, 4))):
        for stereo in (False, True):
            units, first, second, widths = [], [], [], []
            for i, log_size in enumerate(logs):
                band, line = start + i, base + i * 16
                units.append(frame(encode(band, stereo, log_size), stereo, rate=rate))
                level = offsets[band - 6]
                if stereo:
                    # Rank 132 selects (13,15), 129 selects (12,15).
                    # One pulse selects 15. All three have opposite L/R.
                    a, sign, bits = {3: (13, -1, 11), 4: (12, 1, 12), 5: (0, 0, 8)}[log_size]
                    gain = 2**level / math.sqrt(2) if sign else 2**level
                    first.append((line + a, sign * gain))
                    second.append((line + 15, -gain if sign > 0 else gain))
                    widths.append(bits)
                else:
                    # Index 2/4 raises the level by 1/8. Eight late
                    # zeros subtract 1/16 from bands below eight.
                    gain = 2**(level + (1/16 if band < 8 else 1/8)) / math.sqrt(2)
                    first.append((line, -gain))
                    second.append((line + 8, gain))
                    widths.append(37)
            with tempfile.TemporaryDirectory() as tmp:
                trace = Path(tmp) / 'width.jsonl'
                _, pcm = decode(tool, b''.join(units), trace=trace)
                rows = list(map(json.loads, trace.read_bytes().splitlines()))
            used = [r['marks'][3] - r['marks'][2] for r in rows]
            if used != widths or any(r['unallocated'] for r in rows):
                raise AssertionError((rate, stereo, used, widths))
            left = list(map(sum, zip(reference(first), reference(second))))
            compare(pcm[::2] if stereo else pcm, left, 0)
            if stereo:
                compare(pcm[1::2], [-v for v in left], 1)


def check_mid_side_cancellation(tool):
    # Four stereo streams, 19 bands. Model 5 puts all 33 bits in band 17.
    # Two zero refinement indices leave 31 bits for Q=8, midpoint rank 4,
    # and two 14-bit component budgets. K=2. Rank 1 puts pulses at (0,1),
    # rank 2 at (0,2). The last two bits refine band zero.
    primary = '10001' + '001' * 2 + '01' * 2 + '1' * 33 + '00000001'
    allocation = '000' + '0001' + '0000' + '11' + '11101' + '0' * 10 + '1' * 17 + '0' * 33 + '1'
    header = primary + allocation + '00' + '100' + f'{1:011b}00'
    pairs = [pack(header + f'{rank:011b}' + signs + '00') for rank in (1, 2) for signs in ('00', '11')]
    _, pcm = decode(tool, surround_frame([spectral(False, False), *pairs], False, stereo_bandwidth=1))

    # Equal or opposite M/S vectors cancel one channel exactly. Moving
    # just the second pulse leaves a nonzero difference between the two.
    lines = [reference([(336 + i, 2**(7.7236328125 - .25))]) for i in range(3)]
    same = [(a + b) / math.sqrt(2) for a, b in zip(*lines[:2])]
    summed = [(2 * a + b + c) / math.sqrt(6) for a, b, c in zip(*lines)]
    difference = [(b - c) / math.sqrt(2) for b, c in zip(*lines[1:])]
    silence = [0.] * N
    planes = (same, silence, silence, same, summed, difference, difference, summed)
    for channel, plane in enumerate(planes, 2):
        compare(pcm[channel::10], plane, channel)


def check_empty_partition(tool):
    # Model 5, short windows, no hole filling. The 48-bin band at
    # offset 240 has ten equal positive pulses at local bins 14..23.
    # The two Q=6 ranks leave the second child empty by quota (4) or
    # by an explicit endpoint (6). Both restore the same band norm.
    expected = [0.] * N
    amplitude = 2**7.9541015625 / math.sqrt(10)
    for k in range(14, 24):
        block, line = divmod(k, 6)
        for n in range(256):
            t = 128 * block + n - 64
            phase = math.pi * (n + .5) / 128
            window = math.sin(math.pi / 2 * math.sin(phase / 2)**2)
            basis = math.cos((phase + math.pi / 2) * (30 + line + .5))
            expected[t] += amplitude * window * basis * math.sqrt(2 / 128) / 32768
    for index in ('e', 'f'):
        payload = bytes.fromhex('a47fff903d09000000000000000000000000015' + index + 'fff1870000')
        _, pcm = decode(tool, frame(payload, False))
        compare(pcm, expected, 'short window')


def check_masking(tool):
    # Zero primary residuals, eleven coded bands, model 3, slope 0,
    # k=0 and eleven zero deltas. The 44.1 kHz widths give quotas
    # 7,6,5,5,4,3,6,5,6,1,1. A one-bit deficit leaves 48 shape bits.
    prefix = '10001' + '00101' + '1' * 15 + '000' + '0110' + '1011' + '1' * 12
    # On the rank-zero vectors, the sign in the first seven-bit word
    # is negative. Five six-bit words and two five-bit words follow.
    # The last zero bit refines only the first band by -1/4.
    data = frame(pack(prefix + '0000001' + '0' * 41), False, rate=44100)
    info, pcm = decode(tool, data)
    if info['max_deficit_bits'] != 1 or info['allocation_models'][3] != 1:
        raise AssertionError(info)
    lines = (0, 8, 16, 24, 32, 40, 48, 64)
    levels = (8.85546875 - .25, 8.7666015625, 8.3984375, 8.021484375,
              7.8046875, 7.5625, 7.423828125, 7.396484375)
    parts = [reference([(line, (1 if line else -1) * 2**level)]) for line, level in zip(lines, levels)]
    compare(pcm, list(map(sum, zip(*parts))), '44.1 kHz model 3')


def envelope_payload(rate=48000, *, tail=False):
    # Model 0. Primary residuals 0,+2,+2 followed by zeros. The rising
    # bands both receive extra bits. The last spectral pulse is negative.
    prefix = '10001' + '001' + '101' + '0001' + '1' * 14 + '000' + '11100' + '0011'
    if tail:
        # 48 kHz model 0. The 18-bit cap scales boosts (9,13,3,1)
        # to (6,9,2,0). Quotas 9,15,17 leave 8,13,15 shape bits.
        # First refinement uses 1+2+2+14 bits. Rank zero takes 7,10,12.
        return pack(prefix + '0' * 47 + '1' + '0' * 7)
    # Without tail refinement 39 bits remain for three bands.
    sign_bit = 31 if rate == 48000 else 32
    return pack(prefix + '0' * sign_bit + '1' + '0' * (38 - sign_bit))


def profile_mix(order=range(4), set_code='0'):
    """5.1.4 with a rising centre, four unary prediction chains and a centred split."""
    centre = envelope_payload(tail=True), b'\x40', b'\x40'
    pairs = [refinement_payloads(pair) for pair in order]
    units = [surround_frame(streams, i != 0, set_code=set_code) for i, streams in enumerate(zip(centre, *pairs))]
    final = [partition_payload('00000000', tail=True)] + [b'\x40'] * 4
    return (*units, surround_frame(final, False, set_code=set_code))


def profile_reference():
    # One late refinement per coded band follows the first-pass indices.
    levels = (8.85546875 - .375, 10.7666015625 - .4375, 12.298828125 - .4375)
    lines = [reference([(i, sign * 2**level), (0, 0), (0, 0), (0, 0)])
             for i, sign, level in zip((0, 8, 16), (1, 1, -1), levels)]
    lines.append(partition_reference(lead=3))
    return [list(map(sum, zip(*lines))), *(refinement_reference(ch, p, tail=True) for p in range(4) for ch in (0, 1))]


def check_envelope(tool):
    levels = (8.85546875 - .25, 10.7666015625 - .375, 12.298828125 - .375)
    lines = [reference([(i, sign * 2**level)]) for i, sign, level in zip((0, 8, 16), (1, 1, -1), levels)]
    expected = list(map(sum, zip(*lines)))
    # 48 kHz quotas 11,13,15 use 9+10+11 shape bits. At 44.1 kHz
    # quotas 11,14,14 use 9+11+11. Late refinements all have index 0.
    for rate in (48000, 44100):
        data = frame(envelope_payload(rate), False, rate=rate)
        report, pcm = decode(tool, data, masking='envelope')
        compare(pcm, expected, f'{rate} Hz rising envelope')
        default = decode(tool, data)
        if default != decode(tool, data, masking='peak') or default[1] == pcm or report['masking'] != 'envelope':
            raise AssertionError('unexpected ACE masking selection')


def check_surround(tool):
    declarations = {2: 'FC FL FR Ls Rs LFE', 3: 'FC FL FR LFE Lsr Rsr Lss Rss',
                    4: 'FC FL FR Ls Rs LFE TFL TFR TBL TBR'}
    for pairs, layout in declarations.items():
        start = surround(pairs, False)
        data = start + surround(pairs, True)
        first, following = inspect(tool, data)
        if not first['sync'] or following['sync'] or following['offset'] != len(start):
            raise AssertionError('ACE sync boundary')
        for row, mono, stereo in ((first, 6, 10), (following, 5, 9)):
            streams = [(s['channels'], s['bands'], s['bytes']) for s in row['streams']]
            if row['lfe_bytes'] != 18 or streams != [(1, 17, mono)] + [(2, 17, stereo)] * pairs:
                raise AssertionError(row)
        sub = first['declared_speakers'].index('LFE')
        if first['declared_positions'][sub] is not None:
            raise AssertionError('LFE has no fixed direction')
        info, pcm = decode(tool, data)
        order = ['lfe', 'mono_0']
        tones = expected(False, 2)
        for pair in range(pairs):
            order.extend([f'pair_{pair}_0', f'pair_{pair}_1'])
            tones.extend(expected(True, 2, pair))
        # Channel identity is declared by the mask. Test the waveform
        # order independently, without assuming a pair-to-speaker map.
        known = ['LFE', 'FC'] + [None] * (pairs * 2)
        if (info['speakers'] is not None or info['declared_speakers'] != layout.split() or
                info['binding'] != 'partial' or info['coded_speakers'] != known or first['coded_speakers'] != known or
                info['stream_order'] != order or info['channels'] != len(order)):
            raise AssertionError(info)
        for ch, values in enumerate(tones, 1):
            compare(pcm[ch::len(order)], values, ch)
        # Check the low-pass DC gain over all 64 phases, before flush.
        bass = pcm[::len(order)]
        if not all(map(math.isfinite, bass)) or abs(sum(bass[:N]) / N - 4.48 / 128) > 1e-7:
            raise AssertionError('incorrect low-frequency level')
        check_preroll(tool, data, pcm, len(order), [1])
        # The test encoder sends the pairs in reverse declaration order.
        directional = [name for name in layout.split() if name not in ('LFE', 'FC')]
        coded = ['LFE', 'FC']
        for j in reversed(range(pairs)):
            coded.extend(directional[2 * j:2 * j + 2])
        for cut in (0, 1):
            mapped, rendered = decode(tool, data, source_order=','.join(coded), preroll=cut)
            if (mapped['binding'] != 'external' or mapped['coded_speakers'] != coded or
                    mapped['speakers'] != layout.split()):
                raise AssertionError(mapped)
            for dst, name in enumerate(layout.split()):
                src = coded.index(name) + cut * N * len(coded)
                if rendered[dst::len(coded)] != pcm[src::len(coded)]:
                    raise AssertionError(f'wrong source for {name} at cut {cut}')

    for roles in ('FC,LFE,FL,FR,Ls,Rs', 'LFE,FC,FR,FL,Ls,Rs', 'LFE,FC,FL,Rs,Ls,FR',
                  'LFE,FL,FC,FR,Ls,Rs', 'LFE,FC,FL,FR,FL,FR', 'LFE,FC,FL,FR',
                  'LFE,FC,FL,FR,Lss,Rss', 'LFE,FC,FL,FR,Ls,Rs,', ''):
        decode(tool, surround(2, False), source_order=roles, reject=True)


def check_lfe_only(tool):
    for mask, role in ((8, 'LFE'), (0x1000, 'LFE2')):
        for rate in (44100, 48000):
            units = lfe_only(mask, rate=rate)
            data = b''.join(units)
            rows = inspect(tool, data)
            if [(r['sync'], r['lfe_bytes'], r['streams']) for r in rows] != [
                    (True, 18, []), (False, 18, [])] * 2:
                raise AssertionError(rows)
            info, pcm = decode(tool, data)
            if (info['binding'] != 'unique' or info['speakers'] != [role] or info['coded_speakers'] != [role]
                    or info['declared_positions'] != [None] or info['sample_rate'] != rate
                    or info['frames'] != len(pcm) or len(pcm) != 4 * N):
                raise AssertionError(info)
            for start, code in ((0, 1), (2 * N, -2)):
                if abs(sum(pcm[start:start + N]) / N - code * 4.48 / 128) > 1e-7:
                    raise AssertionError(f'incorrect {role} level at sample {start}')
            check_preroll(tool, data, pcm, 1, [1, 3])
            if decode(tool, b''.join(units[2:]))[1] != pcm[2 * N:]:
                raise AssertionError('absolute LFE samples depend on data before sync')

    # Prediction inherits the last sync header. An absent parameter and
    # a predefined lambda both lack a code, distinct from explicit zero.
    for declared, default in ((22, '0'), (0, '10')):
        units = lfe_only(rem_smoothing=(f'11{declared:05b}', default))
        rows = inspect(tool, b''.join(units))
        if [(r['rem_matrix_count'], r['smoothing_code']) for r in rows] != [(1, declared)] * 2 + [(1, None)] * 2:
            raise AssertionError(rows)
    # An explicit update still needs five bits. Only two remain in this byte.
    inspect(tool, lfe_only(rem_smoothing=('11', None))[0], reject=True)
    for mask in (0, 1, 0x1008):
        decode(tool, lfe_only(mask)[0], reject=True)
    decode(tool, lfe_only()[0], source_order='LFE2', reject=True)
    decode(tool, lfe_only()[0] + lfe_only(0x1000)[0], reject=True)
    # Table 9-27. Six-bit residuals with two zero predictor coefficients
    # need a matching set, even when the replacement AU is not a sync.
    residuals = pack('001' + '0' * (6 + 14) + '111' + '0' * 96)
    size = f'{len(residuals):05b}'
    original = lfe_only()[0]
    decode(tool, original + wrap(pack('0000' + size) + residuals))
    changed = '00010' + '11111110' + '100001'
    decode(tool, original + wrap(pack(changed + size) + residuals), reject=True)


def check_rem(tool):
    plain = (surround(2, False) + surround(2, True)) * 2 + surround(2, False)
    expected = decode(tool, plain)[1].tobytes()
    for compat in (False, True):
        for loudness in (False, True):
            data = b''.join(rem_frames(compat=compat, loudness=loudness))
            rows = inspect(tool, data)
            actual = [(r.get('rem_matrix_count'), r.get('smoothing_code')) for r in rows]
            if actual != [(2, 22), (2, 22), (1, 0), (1, 0), (None, None)]:
                raise AssertionError(actual)
            if [bool(r['uhd_static_metadata']) for r in rows] != [loudness] * 4 + [False]:
                raise AssertionError(rows)
            if decode(tool, data)[1].tobytes() != expected:
                raise AssertionError('REM changed coded PCM')
            # With one matrix each variant has at least one alignment bit.
            metadata = rem_metadata(22, compat=compat, loudness=loudness)
            inspect(tool, surround(2, False, metadata=metadata[:-1]), reject=True)
            reference_pair = surround(2, False, metadata=metadata) + surround(2, True)
            fields = ('rem_matrix_count', 'smoothing_code', 'object_gain', 'uhd_static_metadata')
            reference_rows = [[row[k] for k in fields] for row in inspect(tool, reference_pair)]
            reference_pcm = decode(tool, reference_pair)[1]
            changed = metadata[:-1] + bytes([metadata[-1] | 1])
            for padded in (changed, metadata + b'\0', changed + b'\x96\xa5'):
                # The FTOC delimits the metadata. The next predictive AU
                # inherits its matrix, gain and optional loudness record.
                pair = surround(2, False, metadata=padded) + surround(2, True)
                actual = [[row[k] for k in fields] for row in inspect(tool, pair)]
                if actual != reference_rows:
                    raise AssertionError((actual, reference_rows))
                if decode(tool, pair)[1] != reference_pcm:
                    raise AssertionError('metadata extension changed coded PCM')


def check_split_pair(tool):
    first = 2 ** (8.85546875 + 9)
    second = 2 ** (8.85546875 + 614 * 9 / 1024)
    right = reference([(7, -first), (2, second)])
    left = reference([(1, first), (6, -second)])
    for pairs, layout, sources in (
            (0, 'FL FR', ('FR FL',)),
            (1, 'FC FL FR Ls Rs LFE', ('LFE Rs FC Ls FL FR', 'LFE FR FC FL Ls Rs')),
            (3, 'FC FL FR Ls Rs LFE TFL TFR TBL TBR', ('LFE TBR FC TBL Ls Rs TFL TFR FL FR',))):
        data = split_pair(pairs, False) + split_pair(pairs, True)
        declared = layout.split()
        count = len(declared)
        known = ['LFE'] + [None] * (count - 1) if pairs else [None, None]
        signals = [right, *expected(False, 2), left] if pairs else [right, left]
        for pair in range(pairs):
            signals.extend(expected(True, 2, pair))
        raw, pcm = decode(tool, data)
        sync, _ = inspect(tool, data)
        for row in (raw, sync):
            if (row['binding'] != 'partial' or row['coded_speakers'] != known
                    or row['speakers'] is not None or row['declared_speakers'] != declared):
                raise AssertionError(row)
        for i, signal in enumerate(signals, count - len(signals)):
            compare(pcm[i::count], signal, i)
        for source in sources:
            order = source.split()
            for cut in (0, 1):
                info, mapped = decode(tool, data, source_order=','.join(order), preroll=cut)
                if info['binding'] != 'external' or info['coded_speakers'] != order or info['speakers'] != declared:
                    raise AssertionError(info)
                for i, name in enumerate(declared):
                    if mapped[i::count] != pcm[order.index(name) + cut * N * count::count]:
                        raise AssertionError(f'wrong split source for {name} at cut {cut}')

    # Either 5.1 pair can occupy the stereo slot. Crossed and reversed pairs fail.
    data = split_pair(1, False)
    for roles in ('LFE,Rs,FC,Ls,FR,FL', 'LFE,Rs,FC,FL,Ls,FR', 'Rs,LFE,FC,Ls,FL,FR'):
        decode(tool, data, source_order=roles, reject=True)
    # A new grouping under the same mask would give the pending MDCT
    # overlaps and the external map a different source identity.
    decode(tool, data + surround(2, False), source_order='LFE,Rs,FC,Ls,FL,FR', reject=True)


def check_mixed_groups(tool):
    data = b''.join(mixed_groups())
    raw, pcm = decode(tool, data)
    if (raw['binding'] != 'partial' or raw['coded_speakers'] != ['LFE'] + [None] * 8
            or raw['speakers'] is not None or raw['allocation_models'] != [0, 8, 0, 1, 1, 2]
            or raw['estimated_masking_streams'] != 1 or raw['over_budget_streams'] != 2
            or raw['max_deficit_bits'] != 1 or raw['max_spare_bits']):
        raise AssertionError(raw)
    # Four actual bits remain for every BC pulse. The middle two
    # quotas are each corrected down by one bit before reading the rank.
    level = 9
    tones = []
    for i in range(4):
        tones.append((2 * i + 1, (-1)**i * 2**(8.85546875 + level)))
        level = math.floor(614 * level) / 1024
    target = reference(tones)
    for i in range(4):
        compare(pcm[9 * N * i + 1:9 * N * (i + 1):9], target[N * i:N * (i + 1)], f'BC AU {i}')
    others = expected(False, 3)
    for pair in range(3):
        others.extend(expected(True, 3, pair))
    for c, signal in enumerate(others, 2):
        compare(pcm[c::9], signal + [0.] * N, c)
    check_preroll(tool, data, pcm, 9, [1, 2, 3])

    declared = 'FC FL FR Ls Rs LFE BC TFL TFR'.split()
    coded = 'LFE BC FC TFL TFR Ls Rs FL FR'.split()
    info, mapped = decode(tool, data, source_order=','.join(coded))
    if info['binding'] != 'external' or info['speakers'] != declared or info['coded_speakers'] != coded:
        raise AssertionError(info)
    for i, role in enumerate(declared):
        if mapped[i::9] != pcm[coded.index(role)::9]:
            raise AssertionError(f'incorrect mixed stream assignment for {role}')


def pair_switches(order=range(4)):
    """5.1.4. Two coded bands per stereo pair, with independent allocation histories."""
    # First lognorm residuals: (+3,+1), (+4,+1), (+9,+1), (+4,+1).
    # Models 1, 0, 2, 3 with slopes 2, 7, 0, 4. OOA's masking rule
    # gives the first band 6, 12-6, 6 extra bits in the last three.
    # Model 3's two zero steps and k=0 cost the estimated three bits.
    # Enumerating the Q10 intercepts gives 929, 959, 913 and 945.
    sync = (('0101', '01 001 0000'), ('1101', '00 00000001 1'),
            ('0100001', '100 1 0000'), ('1101', '101 00001 1 11'))
    # Model 4, k=2. The first quota changes by +/-6 bits or holds,
    # and the second stays at 12. Model 5 starts over from zero.
    up = '110 001 011 001'
    down = '110 001 101 001'
    hold = '110 001 001 001'
    reset14 = '1110 01 000010 1101 1001'  # (7,6) << 1
    reset20 = '1110 001 00011 1011 0111'  # (5,3) << 2
    changes = ((up, hold, down, down), (down, reset14, up, reset20), (hold, up, hold, down))
    # Two bands of eight bins, L/R with equal budgets. At 14 bits
    # both sides carry three pulses at bin 0. At 20 bits, four pulses
    # collide at bins 2..7 (long codes in the 330-symbol alphabet).
    first_bits = ((14, 20, 20, 20), (20, 20, 14, 14), (14, 14, 20, 20), (14, 20, 20, 14))
    for i, quotas in enumerate(first_bits):
        streams = [spectral(False, i != 0) if i < 2 else b'\x40']
        for pair in order:
            large = quotas[pair] == 20
            bits = '10001'
            if not i:
                residual, model = sync[pair]
                bits += residual + '011' + '0101' + '1' * 30 + '000 11101 0000 101'
            else:
                # Left residual +4 or +2, right residual 0. No change
                # in the number of coded or MS-mono bands.
                model = changes[i - 1][pair]
                bits += ('10001' if large else '101') + '01' + '1' * 32 + '000 1 1 101'
            bits += model
            for side, line in enumerate((2 + pair, 7 - pair)):
                rank = 330 - math.comb(11 - line, 4)
                bits += (f'{rank + 182:09b}' if large else '000000') + str((i + side) % 2)
            # The last band uses six bits on the left and four on the
            # right. Two late bits refine the first band's lognorms.
            j = (i + pair) % 4
            left = 36 - math.comb(9 - j, 2)
            bits += f'{left:05b}1{7 - j:03b}0{j:02b}'
            streams.append(pack(bits.replace(' ', '')))
        yield surround_frame(streams, i != 0)


def check_pair_switches(tool):
    data = b''.join(pair_switches())
    info, pcm = decode(tool, data)
    if (info['binding'] != 'partial' or info['speakers'] is not None
            or info['allocation_models'] != [1, 3, 1, 1, 10, 2] or info['estimated_masking_streams'] != 3
            or info['over_budget_streams'] or info['max_spare_bits']
            or info['coded_speakers'] != ['LFE', 'FC'] + [None] * 8):
        raise AssertionError(info)

    # Tables 9-46, 9-74, 10-4 and 10-9..10. Work in Q10 before
    # exponentiation. Only band 0 has primary residuals or refinements.
    residuals = ((3, 4, 2, 2), (4, 4, 2, 4), (9, 2, 4, 4), (4, 2, 4, 2))
    for pair, left in enumerate(residuals):
        for side in (0, 1):
            low, high = [], []
            a = b = 0
            for i, delta in enumerate((1, 0, 0, 0) if side else left):
                j = (i + pair) % 4
                correction = 256 if j & (2 >> side) else -256
                a = a * 614 // 1024 + delta * 1024 + correction
                b = b * 594 // 1024 + delta * (1024 if i else 947)
                # This encoder uses line zero for the smaller left residuals.
                line = (7 - pair if side else 2 + pair) if left[i] >= 4 else 0
                low.append((line, (-1)**(i + side) * 2**(8.85546875 + a / 1024)))
                high.append((15 - j if side else 8 + j, (1 if side else -1) * 2**(8.7666015625 + b / 1024)))
            signal = [x + y for x, y in zip(reference(low), reference(high))]
            channel = 2 + 2 * pair + side
            for start in range(0, 4 * N, N):
                compare(pcm[10 * start + channel:10 * (start + N):10], signal[start:start + N],
                        f'pair {pair} side {side} AU {start // N}')

    check_preroll(tool, data, pcm, 10, [1, 2, 3])
    # Reorder whole encoded streams and their production records together.
    # The same speaker must receive the same samples in every permutation.
    coded = 'LFE FC TBL TBR TFL TFR Ls Rs FL FR'.split()
    declared = 'FC FL FR Ls Rs LFE TFL TFR TBL TBR'.split()
    for order in permutations(range(4)):
        source = coded[:2] + [coded[2 + 2 * p + c] for p in order for c in range(2)]
        encoded = b''.join(pair_switches(order))
        info, mapped = decode(tool, encoded, source_order=','.join(source))
        # One side of each of three streams also fixes the fourth.
        hints = ','.join(role if i in (2, 5, 6) else '_' for i, role in enumerate(source))
        partial, inferred = decode(tool, encoded, source_order=hints)
        if partial != info or inferred != mapped:
            raise AssertionError(f'partial order changed the decoded output for {hints}')
        if info['binding'] != 'external' or info['speakers'] != declared or info['coded_speakers'] != source:
            raise AssertionError(info)
        for i, role in enumerate(declared):
            if mapped[i::10] != pcm[coded.index(role)::10]:
                raise AssertionError(f'incorrect assignment for {role} in {source}')


    # Two unassigned pairs still admit a swap. Deliver the coded PCM.
    hints = '_,_,TBL,_,_,TFR,_,_,_,_'
    inspected = inspect(tool, data, source_order=hints)[0]
    info, coded_pcm = decode(tool, data, source_order=hints)
    if coded_pcm != pcm:
        raise AssertionError('incomplete assignment changed coded PCM order')
    for row in (inspected, info):
        if (row['binding'] != 'partial' or row['speakers'] is not None or
                row['coded_speakers'] != coded[:6] + [None] * 4):
            raise AssertionError(row)
    for invalid in ('_,_,TBL,_,_,TBR,_,_,_,_', '_,_,_,TBL,_,_,_,_,_,_', '_,_,TBL'):
        inspect(tool, data, source_order=invalid, reject=True)
        decode(tool, data, source_order=invalid, reject=True)


def check_reference_order(tool):
    """Only a unique legal assignment can be used to reorder the decoded planes."""
    from verify_audio_tests import write_wave

    script = Path(__file__).resolve().parents[1] / 'tools/dts_ace_order.py'
    with tempfile.TemporaryDirectory() as folder:
        source = Path(folder) / 'source.dtsx'
        wave = Path(folder) / 'reference.wav'

        def run(expected_status, *options, reference_file=wave):
            result = subprocess.run([sys.executable, '-B', script, tool, source, reference_file, '--atol', '1e-6', *options],
                                    capture_output=True)
            if expected_status == 'invalid':
                if result.returncode != 2 or result.stdout:
                    raise AssertionError(result)
                return
            code = {'verified': 0, 'ambiguous': 1, 'unmatched': 1, 'decode_failed': 2}[expected_status]
            if result.returncode != code:
                raise AssertionError(result)
            report = json.loads(result.stdout)
            whole = expected_status == 'verified' and '--per-streamset' not in options
            if report['status'] != expected_status or ('ace_source_order' in report) != whole:
                raise AssertionError(report)
            return report

        # Three independently computed IMDCT planes fix four pairs. WAVE
        # orders FL, TFR, TBL by mask, unlike either ACE ordering.
        source.write_bytes(surround(4, False) + surround(4, True))
        pairs = [expected(True, 2, i) for i in range(4)]
        planes = [pairs[3][0], pairs[1][1], pairs[0][0]]
        write_wave(wave, 48000, planes, extensible=True, mask=0xc001)
        report = run('verified')
        order = 'LFE,FC,TBL,TBR,TFL,TFR,Ls,Rs,FL,FR'
        if (report['ace_source_order'] != order or report['reference_order'] != ['FL', 'TFR', 'TBL']
                or max(report['max_abs'].values()) > 1e-6 or report['frames'] != 2 * N):
            raise AssertionError(report)
        run('invalid', '--reference-order', 'FL,TBL,TFR')

        # The sync AU alone has no predicted parameter. Its speaker
        # identities can be unique while the decoder syntax is ambiguous.
        sync = surround(4, False)
        source.write_bytes(sync)
        write_wave(wave, 48000, [expected(True, 1, p)[c] for p, c in ((3, 0), (1, 1), (0, 0))],
                   extensible=True, mask=0xc001)
        tied = run('ambiguous', '--select-profile')
        if 'file_options' in tied or 'ace_prediction' in tied:
            raise AssertionError(tied)
        pinned = run('verified', '--select-profile', '--ace-prediction', 'uniform11')
        if (pinned['ace_source_order'] != order or pinned['ace_spectral_profile'] != 'default'
                or not any(t.get('failed_bit') == 48 for t in pinned['profile_trials'])):
            raise AssertionError(pinned)
        run('invalid', '--select-profile', '--ace-partition', 'slot')
        source.write_bytes(sync[:-1])
        run('invalid', '--select-profile')
        source.write_bytes(surround_frame([b'\x01'] * 5, False))
        rejected = run('decode_failed', '--select-profile')
        if any(t['failed_stream'] != 0 or t['failed_bit'] != 8 for t in rejected['profile_trials']):
            raise AssertionError(rejected)
        source.write_bytes(sync + surround(4, True))

        # With only two anchors two pairs can still swap. Matches
        # also fail if the reference assigns FL and FR to different streams.
        write_wave(wave, 48000, planes[:2])
        run('ambiguous', '--reference-order', 'FL,TFR')
        run('unmatched', '--reference-order', 'FL,FR')
        partial = run('ambiguous', '--select-profile', '--reference-order', 'FL,TFR')
        if partial.get('ace_source_hints') != 'LFE,FC,_,_,TFL,TFR,_,_,FL,FR' or 'file_options' in partial:
            raise AssertionError(partial)
        run('unmatched', '--select-profile', '--reference-order', 'FL,FR')
        run('invalid')

        # A track keeps one spectral profile across order changes.
        # Each section separately matches a different profile.
        plain = source.read_bytes()
        source.write_bytes(plain + b''.join(profile_mix(set_code='10')))
        trial = profile_reference()
        write_wave(wave, 48000, [a + trial[i] for a, i in zip(planes, (7, 4, 1))], extensible=True, mask=0xc001)
        run('unmatched', '--select-profile', '--per-streamset')
        source.write_bytes(plain)
        write_wave(wave, 48000, [p[N:] for p in planes])
        run('invalid', '--reference-order', 'FL,TFR,TBL')
        tail = run('verified', '--reference-order', 'FL,TFR,TBL', '--preroll', '1')
        if tail['ace_source_order'] != order or tail['frames'] != N:
            raise AssertionError(tail)

        # The strongest grouping occurs only in the middle. Its first
        # pair determines which split mono slot belongs to the centre.
        units = regrouped(4, sync=True)
        source.write_bytes(b''.join(units[2:] + units[2:4]))
        split = [pairs[2][0], pairs[0][1], expected(False, 2)[0]]
        fixed = [a + b + a for a, b in zip(split, planes)]
        write_wave(wave, 48000, fixed, extensible=True, mask=0xc001)
        report = run('verified', '--fixed-slots')
        if report['ace_source_order'] != order or report['stereo_stream_counts'] != [3, 4]:
            raise AssertionError(report)
        write_wave(wave, 48000, fixed[:2], extensible=True, mask=0x4001)
        partial = run('ambiguous', '--fixed-slots')
        if partial['ace_source_hints'] != 'LFE,FC,_,_,TFL,TFR,_,_,FL,FR':
            raise AssertionError(partial)
        write_wave(wave, 48000, [fixed[2]], extensible=True, mask=0x8000)
        combined = run('verified', '--fixed-slots', '--ace-source-order', partial['ace_source_hints'])
        if combined['ace_source_order'] != order:
            raise AssertionError(combined)
        write_wave(wave, 48000, [p[:-1] for p in fixed], extensible=True, mask=0xc001)
        run('unmatched', '--fixed-slots', '--reference-start', '1')
        # The middle segment puts FL in a different pair than both ends.
        write_wave(wave, 48000, [split[0] + pairs[0][0] + split[0]], extensible=True, mask=1)
        run('unmatched', '--fixed-slots')

        # A new set under the same mask puts FL in a different slot.
        # Its remaining pairs are still interchangeable. Only the first
        # set receives additional evidence for the height channels.
        def segment(code):
            return b''.join(surround(4, pred, set_code=code) for pred in (False, True))

        source.write_bytes(segment('0') + segment('10'))
        window = pairs[3][0][-211:] + pairs[0][0][:117]
        write_wave(wave, 48000, [window], extensible=True, mask=1)
        extra = Path(folder) / 'anchors.wav'
        write_wave(extra, 48000, [planes[1][:200], planes[2][:200]])
        options = ('--per-streamset', '--reference-start', str(2 * N - 211),
                   '--reference-window', '0', 'TFR,TBL', extra)
        a, b = run('ambiguous', *options)['segments']
        if (a['ace_source_order'] != order or b['ace_source_hints'] != 'LFE,FC,FL,FR,_,_,_,_,_,_'
                or [a['reference_windows'][0]['frames'], b['reference_windows'][0]['frames']] != [211, 117]):
            raise AssertionError((a, b))
        window[-1] += .01
        write_wave(wave, 48000, [window], extensible=True, mask=1)
        a, b = run('unmatched', *options)['segments']
        if a['status'] != 'verified' or b['status'] != 'unmatched' or 'ace_source_roles' in b:
            raise AssertionError((a, b))
        # No reference in the second set. A non-sync switch also cannot
        # start an independent reader, even with full reference coverage.
        write_wave(wave, 48000, [pairs[3][0]], extensible=True, mask=1)
        run('invalid', '--per-streamset', '--reference-start', '0')
        source.write_bytes(b''.join(regrouped(4)))
        write_wave(wave, 48000, [fixed[0]], extensible=True, mask=1)
        run('invalid', '--per-streamset')

        # One pair is split into two mono streams in reverse order, with
        # the centre in between. The unreferenced left is fixed by exclusion.
        source.write_bytes(split_pair(3, False) + split_pair(3, True))
        right = reference([(7, -2 ** (8.85546875 + 9)), (2, 2 ** (8.85546875 + 614 * 9 / 1024))])
        planes = [right, *expected(False, 2), pairs[0][0], pairs[1][1]]
        write_wave(wave, 48000, planes)
        hints = ('--reference-order', 'TBR,FC,Ls,TFR')
        report = run('verified', *hints)
        if report['ace_source_order'] != 'LFE,TBR,FC,TBL,Ls,Rs,TFL,TFR,FL,FR':
            raise AssertionError(report)
        right[-1] += .01
        write_wave(wave, 48000, planes)
        run('unmatched', *hints)

        # Two copies of the same left channel are resolved by a distinct
        # right. Only the final six bits (right pulse and refinements) differ.
        pair = spectral(True, False)
        other = spectral(True, False, 1)
        shared_left = pair[:-1] + bytes([(pair[-1] & 0xc0) | (other[-1] & 0x3f)])
        source.write_bytes(surround_frame([spectral(False, False), pair, shared_left], False))
        left = expected(True, 1)[0]
        write_wave(wave, 48000, [left])
        run('ambiguous', '--reference-order', 'FL')
        write_wave(wave, 48000, [left, expected(True, 1, 1)[1]])
        report = run('verified', '--reference-order', 'FL,FR')
        if report['ace_source_order'] != 'LFE,FC,Ls,Rs,FL,FR':
            raise AssertionError(report)

        # Two identical stereo streams remain interchangeable even with
        # all four reference planes present.
        for payload, signals in ((pair, expected(True, 1)), (b'\x40', [[0.] * N] * 2)):
            source.write_bytes(surround_frame([spectral(False, False), payload, payload], False))
            write_wave(wave, 48000, signals * 2)
            run('ambiguous', '--reference-order', 'Ls,Rs,FL,FR')

        # The first and last half-windows have no overlap from the other AU.
        # Each leaves two pairs of identical stereo signals. Their partitions
        # cross, so the two sets of constraints have exactly one common order.
        patterns = ((0, 0, 1, 1), (2, 3, 2, 3))
        source.write_bytes(b''.join(surround_frame([spectral(False, False),
                                                    *(spectral(True, False, i) for i in pattern)], False)
                                    for pattern in patterns))
        left = [expected(True, 1, i)[0] for i in range(4)]
        half = N // 2
        head = [left[patterns[0][i]][:half] for i in (3, 1, 0)]
        tail = [left[patterns[1][i]][half:] for i in (3, 1, 0)]
        head[0][-1] += 5e-7
        other = Path(folder) / 'later.wav'
        write_wave(wave, 48000, head, extensible=True, mask=0x9001)
        write_wave(other, 48000, tail)
        first = run('ambiguous', '--reference-start', '0')
        last = run('ambiguous', '--reference-start', str(3 * half), '--reference-order', 'FL,TFL,TBL',
                   reference_file=other)
        if any(r['ace_source_hints'].split(',') != ['LFE', 'FC'] + ['_'] * 8 for r in (first, last)):
            raise AssertionError((first, last))
        options = ('--reference-start', '0', '--reference-window', str(3 * half), 'FL,TFL,TBL', other)
        report = run('verified', *options)
        if (report['ace_source_order'] != order or report['frames'] != 2 * N
                or not 4e-7 < report['max_abs']['FL'] <= 1e-6
                or [(w['start_sample'], w['frames']) for w in report['reference_windows']] != [(0, half), (3 * half, half)]):
            raise AssertionError(report)
        reverse = run('verified', '--reference-start', str(3 * half), '--reference-order', 'FL,TFL,TBL',
                      '--reference-window', '0', 'mask', wave, reference_file=other)
        if reverse['ace_source_order'] != order or reverse['max_abs'] != report['max_abs']:
            raise AssertionError(reverse)
        run('invalid')  # A short primary WAVE needs an explicit offset.
        run('invalid', '--reference-start', '-1')
        run('invalid', '--reference-start', '0', '--reference-window', str(3 * half + 1), 'FL,TFL,TBL', other)
        write_wave(other, 48000, [head[1]])
        run('unmatched', '--reference-start', '0', '--reference-window', '0', 'FL', other)


def check_streamset_ids(tool):
    first, next_au = spectral(True, False), spectral(True, True)

    def pair(code, rate=48000):
        return (frame(first, True, set_code=code, padding=3, rate=rate) +
                frame(next_au, True, sync=False, set_code=code))

    # Table 8-16. The final 16-bit field starts at 41. The two largest
    # IDs differ only in the low bit. ID 65536 also tests against ID 0.
    plain = decode(tool, pair('0') * 2)[1]
    wide = '1' * 16 + f'{65536 - 41:016b}'
    largest = '1' * 32
    for code in ('10', '11111110', wide, largest):
        data = pair(code) * 2
        rows = inspect(tool, data)
        if [r['sync'] for r in rows] != [1, 0, 1, 0]:
            raise AssertionError(rows)
        if decode(tool, data)[1].tobytes() != plain.tobytes():
            raise AssertionError('stream set ID changed prediction or window overlap')
        check_preroll(tool, data, plain, 2, [1, 2, 3])

    # Table 9-15. A new set sends its own composition and absolute
    # spectrum even outside a sync AU. Reappearing IDs start afresh too.
    replacement = '1' * 31 + '0'
    header = '000' + replacement + '1000' + payload_size(len(first))
    changed = wrap(pack(header) + first)
    for rate in (44100, 48000):
        stream = pair(largest, rate) + changed + frame(next_au, True, sync=False, set_code=replacement)
        stream += pair(largest, rate) + pair(wide, rate) + pair('0', rate)
        rows = inspect(tool, stream)
        if [r['sync'] for r in rows] != [1, 0, 0, 0, 1, 0, 1, 0, 1, 0]:
            raise AssertionError(rows)
        _, pcm = decode(tool, stream)
        # Each set ends at the middle of its last 2N IMDCT window.
        for ch, samples in enumerate(expected(True, 2)):
            compare(pcm[ch::2], samples * 5, ch)
        check_preroll(tool, stream, pcm, 2, [1, 2, 3, 4, 9])

    # These two masks share the speaker role names. Their elevations
    # differ, so even inspection requires an explicit set replacement.
    high = frame(first, True, mask=0x20)
    top = frame(first, True, mask=0x40000)
    inspect(tool, high + top, reject=True)
    decode(tool, high + top, reject=True)
    moved = high + frame(first, True, mask=0x40000, set_code='10')
    if [row['declared_positions'][0]['elevation'] for row in inspect(tool, moved)] != [45, 60]:
        raise AssertionError('replacement bed lost its elevation')
    decode(tool, moved, reject=True)  # Fixed-layout PCM export.

    # Two independent monos occupy the same number of planes as a stereo
    # stream but no longer bind its left and right members by position.
    mono = spectral(False, False)
    two_mono = '11111110' + '0' + '1100' + '0' + '00000'
    other = wrap(pack('000' + replacement + two_mono + payload_size(len(mono)) * 2) + mono * 2)
    compact = frame(first, True, compact=True)
    truncated = wrap(pack('1101100' + '1' * 17), bytes([1, 0, 8]))
    for stream in (pair(largest) + other, pair(largest) + compact, compact + pair(largest), truncated):
        inspect(tool, stream, reject=True)
        decode(tool, stream, reject=True)


def regrouped(pairs, *, sync=False):
    # One pair becomes two mono streams in ID 1. Reuse ID 0 after
    # that set for a cold start, keeping the same flattened source order.
    if pairs == 1:
        original = (frame(spectral(True, False), True), frame(spectral(True, True), True, sync=False))
    else:
        original = (surround(pairs, False), surround(pairs, True))
    single = (split_pair(pairs - 1, False, set_code='10', sync=sync),
              split_pair(pairs - 1, True, set_code='10'))
    return (*original, *single, *original)


def regrouped_reference(pairs):
    """Analytic full-band PCM in the fixed slot order, excluding LFE."""
    # Each stream set starts with absolute pulses. The following AU uses
    # the preceding lognorms, then the set ends with its own IMDCT tail.
    first = 2 ** (8.85546875 + 9)
    second = 2 ** (8.85546875 + 614 * 9 / 1024)
    mono = [reference([(7, -first), (2, second)]), *expected(False, 2),
            reference([(1, first), (6, -second)])]
    stereo = [ch for i in range(pairs) for ch in expected(True, 2, i)]
    if pairs == 1:
        full, split = stereo, mono[::2]
    else:
        full, split = [*expected(False, 2), *stereo], mono + stereo[:-2]
    return [a + b + a for a, b in zip(full, split)]


def check_regrouping(tool):
    for pairs, source in [(1, 'FL,FR'), (2, 'LFE,FC,Ls,Rs,FL,FR'), (3, 'LFE,FC,Lss,Rss,Lsr,Rsr,FL,FR'),
                          (4, 'LFE,FC,TBL,TBR,TFL,TFR,Ls,Rs,FL,FR')]:
        data = b''.join(regrouped(pairs))
        signals = regrouped_reference(pairs)
        info, pcm = decode(tool, data, source_order=source)
        order = source.split(',')
        if info['coded_speakers'] != order or info['frames'] != 6 * N:
            raise AssertionError(info)
        for i, name in enumerate(order if pairs == 1 else order[1:]):
            index = info['speakers'].index(name)
            compare(pcm[index::len(order)], signals[i], name)
        checked = b''.join(regrouped(pairs, sync=True))
        if decode(tool, checked, source_order=source)[1] != pcm:
            raise AssertionError('stream set restart depends on the FTOC sync flag')
        check_preroll(tool, data, pcm, len(order), (1, 2, 3, 4, 5), source_order=source)

    units = regrouped(2)
    data = b''.join(units)
    # Knowing the centre and first surround resolves both groupings.
    # A single surround hint resolves the first grouping only.
    hint = '_,FC,Ls,_,_,_'
    rows = inspect(tool, data, source_order=hint)
    if [[stream['channels'] for stream in row['streams']] for row in rows] != (
            [[1, 2, 2]] * 2 + [[1, 1, 1, 2]] * 2 + [[1, 2, 2]] * 2):
        raise AssertionError(rows)
    if decode(tool, data, source_order=hint) != decode(tool, data, source_order='LFE,FC,Ls,Rs,FL,FR'):
        raise AssertionError('partial source hints changed the recovered order')
    for order in (None, '_,_,Ls,_,_,_'):
        inspect(tool, data, source_order=order, reject=True)
        decode(tool, data, source_order=order, reject=True)
    isolated = regrouped(2, sync=True)
    coded = [decode(tool, b''.join(isolated[i:i + 2]))[1] for i in (0, 2, 4)]
    for order in (None, '_,_,Ls,_,_,_', 'LFE,FC,Ls,Rs,FL,FR'):
        slots, raw = decode(tool, data, source_order=order, calibration=True)
        if (slots['binding'] != 'calibration' or slots['speakers'] is not None
                or slots['stereo_stream_counts'] != [1, 2] or raw != coded[0] + coded[1] + coded[2]):
            raise AssertionError(slots)
    # The mono slots can be in right-left order in isolation. Combining
    # them would reverse a stereo pair. ID 0 cannot change groups in place.
    reversed_pair = split_pair(1, False, set_code='10') + units[4]
    decode(tool, reversed_pair, source_order='LFE,FC,Rs,Ls,FL,FR', reject=True)
    decode(tool, reversed_pair, source_order='_,_,Ls,_,_,_', reject=True)
    decode(tool, units[0] + split_pair(1, False), source_order=hint, reject=True)
    # The same speaker roles at different elevations still change geometry.
    raised = bytes([1, 0]) + pack('01111' + f'{0xc000f:032b}' + '00')
    split = split_pair(3, False, set_code='10', metadata=raised)
    decode(tool, surround(4, False) + split, source_order='LFE,FC,TBL,TBR,TFL,TFR,Ls,Rs,FL,FR', reject=True)
    decode(tool, reversed_pair, source_order='LFE,FC,Rs,Ls,FL,FR', calibration=True, reject=True)
    decode(tool, units[0] + split_pair(1, False), calibration=True, reject=True)
    decode(tool, surround(4, False) + split, calibration=True, reject=True)


def check_trace(tool):
    with tempfile.TemporaryDirectory() as folder:
        path = Path(folder) / 'trace.jsonl'
        data = b''.join(refinement_units())
        options = dict(prediction='unary21', refinement='per-bin-tail', partition='centered',
                       masking='envelope', lts='change', preroll=1)
        if decode(tool, data, trace=path, **options) != decode(tool, data, **options):
            raise AssertionError('ACE tracing changed the PCM or summary')
        initial, following, held = map(json.loads, path.read_bytes().splitlines())
        # The first 14-bit band leaves 12 shape bits. The uncoded tail
        # uses 16 more first-pass bits per channel. Both norms start equal.
        if (initial['lognorm_0'] != [11.85546875] or initial['lognorm_1'] != initial['lognorm_0']
                or initial['alloc'] != [12] or initial['refinement'] != [1] or initial['active'] != 2
                or initial['marks'] != [50, 74, 108, 118, 120] or initial['masking'] != 'envelope'
                or following['lognorm_0'] == following['lognorm_1'] or held['intercept'] != -1):
            raise AssertionError((initial, following, held))

        # The rising envelope adds 3 and 5 bits before refinement.
        path = Path(folder) / 'envelope.jsonl'
        decode(tool, frame(envelope_payload(), False), masking='envelope', trace=path)
        envelope = json.loads(path.read_bytes())
        if (envelope['peak'] != [0, 3, 5] or envelope['alloc'] != [11, 12, 14]
                or envelope['refinement'] != [0, 1, 1]):
            raise AssertionError(envelope)

        # Reject aliases to the input or newly opened PCM before truncation.
        data = frame(spectral(True, False), True)
        source, target = Path(folder) / 'in.dtsx', Path(folder) / 'out.pcm'
        source.write_bytes(data)
        for existing in (source, target):
            result = subprocess.run([tool, 'decode', 'dts-ace', source, target, '--ace-trace', existing],
                                    capture_output=True)
            if result.returncode != 1 or target.exists() or source.read_bytes() != data:
                raise AssertionError(result)

        # Two model-5 variants, with and without a basic curve. Coding
        # stops on the other four streams after AU 1.
        path = Path(folder) / 'groups.jsonl'
        units = list(mixed_groups())
        decode(tool, b''.join(units), trace=path)
        rows = list(map(json.loads, path.read_bytes().splitlines()))
        if ([(r['au'], r['offset'], r['sync'], r['stream']) for r in rows] !=
                [(i, sum(map(len, units[:i])), i == 0, j) for i in range(4) for j in range(5)]
                or [r['intercept'] for r in rows[::5]] != [-1, 767, -1, 0]
                or [r['unallocated'] for r in rows[::5]] != [0, -1, -1, 0]
                or any('model' in r for r in rows if r['coding_mode'] == 1)):
            raise AssertionError(rows)

        # A truncated second pair fails only after one PCM block was emitted.
        path = Path(folder) / 'failure.jsonl'
        start = surround(2, False) + surround(2, True)
        bad = surround_frame([spectral(False, True), spectral(True, True), b'\x01'], True)
        decode(tool, start + bad, trace=path, reject=True)
        *decoded, failure = map(json.loads, path.read_bytes().splitlines())
        if ([(r['au'], r['stream']) for r in decoded] != [divmod(i, 3) for i in range(8)]
                or failure != dict(au=2, offset=len(start), sync=False, failed_stream=2,
                                   failed_bit=8, error='short_ace_payload')):
            raise AssertionError((decoded, failure))

        # The compact diagnostic must distinguish a spectral rejection
        # after valid AUs from an outer framing error or success.
        for case, data, status in (('payload', start + bad, 1), ('frame', start[:-1], 1), ('ok', start, 0)):
            source.write_bytes(data)
            path = Path(folder) / f'{case}.jsonl'
            result = subprocess.run([tool, 'decode', 'dts-ace', source, target, '--ace-trace-failure', path],
                                    capture_output=True)
            if result.returncode != status or target.exists() != (status == 0):
                raise AssertionError(result)
            rows = list(map(json.loads, path.read_bytes().splitlines()))
            if rows != ([failure] if case == 'payload' else []):
                raise AssertionError((case, rows))



def check_trace_diff(tool):
    """The offline comparison reads the rows that --ace-trace writes."""
    script = Path(__file__).resolve().parents[1] / 'tools/dts_ace_trace_diff.py'

    def compare(a, b, *options):
        result = subprocess.run([sys.executable, '-B', script, a, b, '--json', *options],
                                capture_output=True, text=True)
        if result.returncode not in (0, 1):
            raise AssertionError(result)
        return result.returncode, json.loads(result.stdout)

    with tempfile.TemporaryDirectory() as folder:
        data = b''.join(refinement_units())
        options = dict(prediction='unary21', refinement='per-bin-tail', partition='centered', lts='change')
        traces = {}
        for masking in ('peak', 'envelope'):
            traces[masking] = Path(folder) / f'{masking}.jsonl'
            decode(tool, data, trace=traces[masking], masking=masking, **options)
        status, report = compare(traces['peak'], traces['peak'])
        if status or not report['equal'] or report['rows_compared'] != 3:
            raise AssertionError(report)
        status, report = compare(traces['peak'], traces['envelope'])
        if (status != 1 or report['settings'] != [dict(field='masking', a=['peak'], b=['envelope'])]
                or report['missing'] or report['failure']):
            raise AssertionError(report)

        # A truncated second pair: the shorter decode ends before the failing AU.
        start = surround(2, False) + surround(2, True)
        bad = surround_frame([spectral(False, True), spectral(True, True), b'\x01'], True)
        failed, short = Path(folder) / 'failed.jsonl', Path(folder) / 'short.jsonl'
        decode(tool, start + bad, trace=failed, reject=True)
        decode(tool, start, trace=short)
        status, report = compare(failed, short)
        fail = report['failure']['a']
        if (status != 1 or report['first_difference'] or report['failure']['b'] is not None
                or (fail['au'], fail['failed_stream'], fail['failed_bit'], fail['error'])
                != (2, 2, 8, 'short_ace_payload')
                or [(m['only_in'], m['reason'], m['stream'], m['aus']) for m in report['missing']]
                != [('a', 'after end', 0, '2'), ('a', 'after end', 1, '2')]):
            raise AssertionError(report)

def check_boundaries(tool):
    start = frame(spectral(True, False), True)
    more = frame(spectral(True, True), True, sync=False)
    data = start + more
    plain = decode(tool, start)[1]
    for compact in (False, True):
        for padding in (1, 7):
            padded = frame(spectral(True, False), True, compact=compact, padding=padding)
            row, = inspect(tool, padded)
            if row['padding_bytes'] != padding or row['ace_header_bytes'] != (3 if compact else 4):
                raise AssertionError(row)
            if decode(tool, padded)[1] != plain:
                raise AssertionError('padding changed PCM')

    # With a 32-bit set ID, the sync and prediction headers use 60
    # and 52 bits. Compact headers use 21 and 13, with padding length
    # in the trailer. Fill only the alignment bits before each payload.
    reference_pcm = decode(tool, data * 2)[1]
    for compact, fill, header in ((False, 0x0f, 8), (True, 0x07, 3)):
        def aligned(predicted, padding, delta=0):
            payload = spectral(True, predicted)
            unit = bytearray(frame(payload, True, sync=not predicted, set_code='1' * 32,
                                   compact=compact, padding=padding, size_delta=delta))
            unit[-padding - len(payload) - 1] |= fill
            return unit

        first = aligned(False, 7)
        stream = (first + aligned(True, 1)) * 2
        rows = inspect(tool, stream)
        if [(r['sync'], r['ace_header_bytes'], r['padding_bytes']) for r in rows] != [
                (True, header, 7), (False, header - 1, 1)] * 2:
            raise AssertionError(rows)
        if decode(tool, stream)[1].tobytes() != reference_pcm.tobytes():
            raise AssertionError('ACE header alignment changed PCM')
        check_preroll(tool, stream, reference_pcm, 2, [1, 2, 3])
        for delta in (-1, 1):
            damaged = first + aligned(True, 1, delta)
            inspect(tool, damaged, reject=True)
            decode(tool, damaged, reject=True)

    # Two valid TFL/TFR pairs with different elevations (45 and 60
    # degrees). A continuous output cannot silently change geometry.
    tops = [frame(spectral(True, False), True, mask=m) for m in (0x20, 0x40000)]
    for unit, elevation in zip(tops, (45, 60)):
        info, pcm = decode(tool, unit)
        positions = [{'azimuth': a, 'elevation': elevation} for a in (45, -45)]
        if info['speakers'] != ['TFL', 'TFR'] or info['declared_positions'] != positions or pcm != plain:
            raise AssertionError(info)
    decode(tool, b''.join(tops), reject=True)

    corrupt = bytearray(start)
    corrupt[9] ^= 1
    for invalid in (corrupt, more, start[:-1], data[:-1], start + frame(b'\x40', False),
                    frame(spectral(True, False), True, mask=1),
                    frame(spectral(True, False), True, size_delta=-1),
                    frame(spectral(True, False), True, size_delta=1),
                    start + more + frame(b'\x80', True, sync=False)):
        decode(tool, invalid, reject=True)
    decode(tool, data, preroll=2, reject=True)


def read_androidx(path):
    data = path.read_bytes()
    if hashlib.sha256(data).hexdigest() != '3b1d5cbb9f7350fb19ddd2904ce746ae9a526a2cab9fefd7592c2892a5706919':
        raise ValueError('expected the demuxed sample_dts_uhd.ts from AndroidX Media')
    return data


def androidx_units(data, dump):
    """Split using the Media3 dump and verify every extracted access unit."""
    from dts_mp4_fixture import SYNC
    records = re.findall(r"sample (\d+):\s+time = (\d+)\s+flags = (\d+)\s+"
                         r"data = length (\d+), hash ([0-9A-F]+)", dump.read_text(encoding="utf-8"))
    if len(records) != 234:
        raise ValueError(f'expected 234 AndroidX records, got {len(records)}')
    units, offsets = [], []
    pos = 0
    for i, (index, time, flags, size, digest) in enumerate(records):
        unit = data[pos:pos + int(size)]
        # Java Arrays.hashCode(byte[]) uses signed bytes.
        checksum = 1
        for value in memoryview(unit).cast('b'):
            checksum = (31 * checksum + value) & 0xffffffff
        if (int(index), int(time), int(flags), int(digest, 16)) != (
                i, i * N * 1_000_000 // 48000, int(unit.startswith(SYNC)), checksum):
            raise AssertionError(f'AndroidX AU {i} differs from the Media3 dump')
        units.append(unit)
        offsets.append(pos)
        pos += int(size)
    if pos != len(data):
        raise AssertionError('AndroidX payload size differs from the Media3 dump')
    return tuple(units), offsets


def androidx_lanes(units, rows):
    lanes = [[] for _ in rows[0]['streams']]
    for unit, row in zip(units, rows):
        # Keep each entire full-band payload, including its spare bits.
        # Replace the outer framing only. This sample uses 21 effective
        # bands, 48 kHz and de-emphasis on all five full-band streams.
        offset = len(unit) - row['padding_bytes'] - sum(s['bytes'] for s in row['streams'])
        for lane, stream in zip(lanes, row['streams']):
            size = stream['bytes']
            stereo = stream['channels'] == 2
            header = '1011000' + ('10' if stereo else '0') + '10' if row['sync'] else '0000'
            layout = bytes([1, 0, 8 if stereo else 0]) if row['sync'] else b''
            audio = pack(header + payload_size(size)) + unit[offset:offset + size]
            lane.append(wrap(audio, layout))
            offset += size
    return lanes


def check_envelope_history(tool, data, reports, options):
    # Start all lanes at the same sync point. Subtract prefix counts to
    # isolate the 20 model-4 updates rooted in AU 164.
    rows = reports[93:185]
    units = [data[r['offset']:r['offset'] + r['bytes']] for r in rows]
    lanes = androidx_lanes(units, rows)
    counts = []
    for end in (165 - 93, len(rows)):
        full, pcm = decode(tool, b''.join(units[:end]), **options)
        parts = [decode(tool, b''.join(lane[:end]), **options) for lane in lanes]
        # Lane zero keeps the same noise seed. Other lanes change index.
        if pcm[1::10] != parts[0][1]:
            raise AssertionError('isolated ACE mono history differs from the mix')
        counts.append([info['over_budget_streams'] for info, _ in parts])
        if (sum(counts[-1]) != full['over_budget_streams'] or
                max(info['max_deficit_bits'] for info, _ in parts) != full['max_deficit_bits']):
            raise AssertionError('isolated ACE budget diagnostics differ from the mix')
    deficits = [after - before for before, after in zip(*counts)]
    if deficits[0]:
        raise AssertionError(f'unexpected mono deficit after AU 164: {deficits}')
    print('AU 165..184 negative initial balances by coded stream:', deficits)


def check_androidx_slot(tool, data):
    # AU 185, first stereo pair. With direct ranks in short windows, the
    # 12-bin sub-vectors of band 16 (one short block each) end two bits
    # early. The third pair's bands 18 and 19 recur bit for bit, apart
    # from 2 bits, in the first pair 7 bits earlier. Slot order ends the
    # first pair's spectrum at 2271, where that common run ends, and leaves
    # the saturated model-1 frames and the third pair unchanged.
    options = dict(prediction='unary21', refinement='per-bin-tail', masking='envelope')
    with tempfile.TemporaryDirectory() as folder:
        ends = {}
        for partition in ('centered', 'slot'):
            trace = Path(folder) / f'{partition}.jsonl'
            decode(tool, data, partition=partition, trace=trace, **options)
            rows = [json.loads(line) for line in trace.read_text().splitlines()]
            ends[partition] = {(r['au'], r['stream']): r['marks'] for r in rows
                               if r['stream'] and r['au'] in (138, 162, 185, 232) and 'marks' in r}
    a, b = ends['centered'], ends['slot']
    if (a[185, 1][3], b[185, 1][3], a[185, 3][3], b[185, 3][3]) != (2467, 2271, 2278, 2278):
        raise AssertionError(f'unexpected AU 185 spectrum ends {a[185, 1]}, {b[185, 1]}, {b[185, 3]}')
    saturated = [(138, 2), (138, 4)] + [(au, pair) for au in (162, 232) for pair in range(1, 5)]
    if any(a[key] != b[key] for key in saturated):
        raise AssertionError('slot order moved a saturated model-1 stream')
    print('AU 185 first pair spectrum end: centered', a[185, 1][3], 'slot', b[185, 1][3])


def check_androidx_refinement(tool, data, reports):
    def difference(pcm, ch):
        left, right = pcm[ch::10], pcm[ch + 1::10]
        error = sum((a - b)**2 for a, b in zip(left, right))
        return math.sqrt(error / sum(a * a for a in left))

    # The final sync group has equal primary residuals within every stereo
    # pair. AU 93..137 carries different residuals. Compare coded pairs
    # without assigning speaker identities or assuming reference PCM.
    for start, end in ((93, 138), (187, 234)):
        segment = data[reports[start]['offset']:reports[end]['offset'] if end < len(reports) else None]
        for mode, partition in (('per-band', 'joint'), ('per-bin', 'joint'), ('per-bin-tail', 'joint'),
                                ('per-bin-tail', 'component'), ('per-bin-tail', 'centered')):
            config = dict(prediction='unary21', refinement=mode, partition=partition)
            info, pcm = decode(tool, segment, **config)
            if info['frames'] != (end - start) * N or len(pcm) != info['frames'] * 10:
                raise AssertionError(info)
            ratios = [difference(pcm, ch) for ch in (2, 4, 6, 8)]
            limit = .01 if partition == 'joint' else .00002
            if mode == 'per-bin-tail' and not (max(ratios) < limit if start == 187 else min(ratios) > .5):
                raise AssertionError(f'AU {start}..{end - 1} unexpected stereo difference {ratios}')
            if partition != 'joint':
                check_preroll(tool, segment, pcm, 10, [1, end-start-1], **config)
            print(f'AU {start}..{end - 1} {mode} {partition} ||L-R||/||L|| {min(ratios):.6g}..{max(ratios):.6g}')

    # The second and fourth pairs start at model 1 in AU 138. Compare
    # their long windows through AU 160, including the AU 161 overlap.
    segment = data[reports[93]['offset']:reports[162]['offset']]
    for mode in ('component', 'centered'):
        _, pcm = decode(tool, segment, preroll=139 - 93, prediction='unary21',
                        refinement='per-bin-tail', partition=mode)
        excerpt = pcm[:(161 - 139) * 10 * N]
        ratios = [difference(excerpt, ch) for ch in (4, 8)]
        if not (max(ratios) < .000002 if mode == 'centered' else min(ratios) > .5):
            raise AssertionError(f'AU 139..160 unexpected stereo difference {ratios}')
        print(f'AU 139..160 pairs 2,4 {mode} ||L-R||/||L|| {ratios[0]:.6g}, {ratios[1]:.6g}')


def check_androidx_alignment(tool, data, reports, reference_pcm):
    # This compact 5.1.4 stream has a five-bit LFE length, then five
    # variable-width stream lengths. Padding size, when present, is in
    # the trailer. Invert only unused bits before each first LFE byte.
    variant = bytearray(data)
    for row in reports:
        start = row['offset'] + row['bytes'] - row['audio_bytes']
        sizes = f"{row['lfe_bytes']:05b}" + ''.join(payload_size(s['bytes']) for s in row['streams'])
        skip = 18 if row['sync'] else 4
        used = skip + len(sizes)
        end = start + (used + 7) // 8
        header = int.from_bytes(data[start:end], 'big')
        padding = -used % 8
        if (header >> padding) & ((1 << len(sizes)) - 1) != int(sizes, 2):
            raise AssertionError('unexpected compact ACE stream lengths')
        variant[end - 1] ^= (1 << padding) - 1
    if inspect(tool, variant) != reports or decode(tool, variant)[1].tobytes() != reference_pcm.tobytes():
        raise AssertionError('AndroidX header alignment changed the directory or the PCM')


def check_androidx(tool, path):
    # External regression for the documented sample. The 30 Hz observation
    # and repeated reads check continuity; this sample has no PCM oracle.
    data = read_androidx(path)
    reports = inspect(tool, data)
    if len(reports) != 234 or [i for i, row in enumerate(reports) if row['sync']] != [0, 93, 187]:
        raise AssertionError('unexpected AndroidX sync points')
    info, pcm = decode(tool, data)
    if (sum(info['allocation_models']) != 234 * 5 or not info['estimated_masking_streams'] or
            info['sample_rate'] != 48000 or info['channels'] != 10 or info['access_units'] != 234 or
            info['frames'] != 234 * N or len(pcm) != 234 * N * 10 or info['stream_order'][0] != 'lfe'):
        raise AssertionError(info)
    if not all(map(math.isfinite, pcm)) or not all(any(pcm[i::10]) for i in range(10)):
        raise AssertionError('invalid or silent channel')
    check_androidx_alignment(tool, data, reports, pcm)
    # Project 45 complete cycles between 0.2 and 1.7 s onto both phases.
    bass = pcm[9600 * 10:81600 * 10:10]
    step = math.tau * 30 / 48000
    components = [sum(v * f(i * step) for i, v in enumerate(bass)) for f in (math.cos, math.sin)]
    peak = 2 * math.hypot(*components) / len(bass)
    power = sum(x * x for x in bass) / len(bass)
    if not 0.09 < peak < 0.11 or peak ** 2 < 0.99 * 2 * power:
        raise AssertionError(f'unexpected LFE tone, 30 Hz peak {peak}, total power {power}')
    check_preroll(tool, data, pcm, 10, [1, 93, 187, 233])
    alt, trial = decode(tool, data, prediction='unary21')
    if (info['allocation_prediction'] != 'uniform11' or len(trial) != len(pcm)
            or not all(map(math.isfinite, trial)) or trial[::10] != pcm[::10] or trial == pcm):
        raise AssertionError('prediction must only affect the full-range signals')
    check_preroll(tool, data, trial, 10, [139, 165], prediction='unary21')
    check_androidx_refinement(tool, data, reports)

    # Cover the former differential failure and both sync boundaries.
    # LFE uses its own bitstream and must remain bit-exact.
    for refinement in ('per-bin', 'per-bin-tail'):
        for partition in ('joint', 'component', 'centered', 'slot'):
            options = dict(prediction='unary21', refinement=refinement, partition=partition, masking='envelope')
            result, whole = decode(tool, data, **options)
            if (result['access_units'] != len(reports) or result['allocation_models'] != alt['allocation_models']
                    or result['nonzero_spare_streams'] or len(whole) != len(pcm) or whole[::10] != pcm[::10]
                    or not all(map(math.isfinite, whole)) or not all(any(whole[i::10]) for i in range(10))):
                raise AssertionError(result)
            if partition == 'centered':
                check_preroll(tool, data, whole, 10, [93, 164, 166, 187, 233], **options)
                if refinement == 'per-bin-tail':
                    check_envelope_history(tool, data, reports, options)
            print(f"envelope {refinement} {partition}: {result['over_budget_streams']} negative balances, "
                  f"maximum deficit {result['max_deficit_bits']} bits")
    check_androidx_slot(tool, data)
    for report in (info, alt):
        print(report['allocation_prediction'], report['nonzero_spare_streams'], 'nonzero tails,',
              report['over_budget_streams'], 'negative initial balances')
    print(f'AndroidX 234 AUs, 239616 frames, 30 Hz peak {peak:.6f}, four preroll cuts exact')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tool')
    parser.add_argument('--androidx', type=Path, help='optional demuxed AndroidX DTS-UHD sample')
    args = parser.parse_args()
    check_tones(args.tool)
    check_sync_headers(args.tool)
    check_static_metadata(args.tool)
    check_ambiguous_layouts(args.tool)
    check_prediction(args.tool)
    check_lts_flag(args.tool)
    check_lts_sync_history(args.tool)
    check_refinement(args.tool)
    check_single_side_refinement(args.tool)
    check_partition(args.tool)
    check_partition_width(args.tool)
    check_mid_side_cancellation(args.tool)
    check_empty_partition(args.tool)
    check_masking(args.tool)
    check_envelope(args.tool)
    check_surround(args.tool)
    check_lfe_only(args.tool)
    check_rem(args.tool)
    check_split_pair(args.tool)
    check_mixed_groups(args.tool)
    check_pair_switches(args.tool)
    check_reference_order(args.tool)
    check_streamset_ids(args.tool)
    check_regrouping(args.tool)
    check_boundaries(args.tool)
    check_trace(args.tool)
    check_trace_diff(args.tool)
    if args.androidx:
        check_androidx(args.tool, args.androidx)
