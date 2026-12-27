# SPDX-License-Identifier: Apache-2.0
"""Compare native Core with FFmpeg and optional unmodified libdcaenc v3 streams."""
import argparse
import ctypes as ct
import math
import random
import struct
from pathlib import Path
import subprocess
import tempfile

from cli_tests import get_bits, matroska_tracks, mkv_audio
from streams_oracle import compare_core_pcm, encode, worker
from fixtures.dts_embedded import embedded, split_core


def core_frames(data):
    units = []
    pos = 0
    while pos < len(data):
        if data[pos:pos + 4] != bytes.fromhex('7ffe8001'):
            raise AssertionError('expected BE16 Core')
        size = 1 + (int.from_bytes(data[pos+5:pos+8], 'big') >> 4 & 0x3fff)
        units.append(data[pos:pos+size])
        pos += size
    return units


def in_asset(tool, ff, data, rate, channels, original):
    units = core_frames(data)
    source = b''.join(embedded(units, 19, channels, rate))
    if worker(tool, 'dts-core', source, 'decode')[0] != original:
        raise AssertionError('in-asset Core PCM differs from the separate substream')
    # Compare the recovered IEC bytes with the muxer's original input.
    # A 512-sample carrier reserves 16 bytes for the preamble and gap.
    oversized = max(map(len, units)) > 2032
    wire = worker(tool, 'dts-compatible', source, reject=oversized, options=('--presentation', '0'))
    if oversized:
        return 0
    reference = subprocess.check_output([*ff, '-f', 'dts', '-i', 'pipe:0', '-c:a', 'copy',
                                         '-f', 'spdif', 'pipe:1'], input=data)
    if len(reference) != 2048 * len(units) or wire != reference:
        raise AssertionError('recovered Core carrier differs from FFmpeg spdif')
    return len(reference)


def dual_mono(tool, ff, data, rate):
    # Two distinct tones encoded without SUMF or a header CRC. Keep
    # their original compressed samples and declare A+B on every AU.
    dual = bytearray(data)
    offset = 0
    while offset < len(dual):
        h = dual[offset:offset + 13]
        if h[:4] != bytes.fromhex("7ffe8001") or h[4] & 2 or h[12] & 0x20 or (h[7] & 15) or h[8] >> 6 != 2:
            raise AssertionError("expected independent L/R Core coding")
        dual[offset + 8] = (h[8] & 63) | 0x40
        offset += 1 + (int.from_bytes(h[5:8], 'big') >> 4 & 0x3fff)
    return check_dual(tool, rate, dual, decode_pair(ff, dual))


def decode_pair(ff, data):
    return subprocess.check_output([*ff, '-flags', '+bitexact', '-f', 'dts', '-i', 'pipe:0',
                                    '-f', 'f32le', 'pipe:1'], input=data)


def check_dual(tool, rate, dual, fixed, *, tail=False):
    for ch, mode in enumerate(('dts-mono-a', 'dts-mono-b')):
        raw, info = worker(tool, mode, dual, 'decode')
        expected = b''.join(fixed[i:i + 4] for i in range(ch * 4, len(fixed), 8))
        if raw != expected or info['sample_rate'] != rate or info['speakers'] != ['FC']:
            raise AssertionError(f'{mode}, {rate} Hz: selected signal differs from reference')
        if tail:
            count = len(expected) // (512 * 4) - 1
            last, _ = worker(tool, mode, dual, 'decode', options=('--preroll', str(count)))
            if last != expected[-512*4:] or not any(last):
                raise AssertionError(f'{mode}, {rate} Hz: missing or incorrect terminal window')
    return len(fixed) // 4


def compare_spans(tool, ffmpeg, fixture):
    # FFmpeg sees the original Core only. OOA receives a split header,
    # uneven continuation sizes and inherited ExSS static fields.
    ff = [ffmpeg, '-nostdin', '-v', 'error']
    stereo = transmitted = 0
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        subprocess.run([fixture, root], check=True)
        for distance in (2, 4, 8):
            original = core_frames((root / f'core-span-{distance * 512}.dts').read_bytes())
            for rate, sfreq in ((32000, 3), (44100, 8), (48000, 13)):
                units = [c[:8] + bytes([(c[8] & 0xc3) | sfreq << 2]) + c[9:] for c in original]
                data = b''.join(units)
                source = b''.join(part for unit in units for part in split_core(
                    unit, distance, cuts=(4, *range(256, len(unit), 128)), inherit=True, rate=rate))
                pcm, info = worker(tool, 'dts-core', source, 'decode')
                if info['sample_rate'] != rate or info['core_frames'] != len(units):
                    raise AssertionError(info)
                main, _, _ = compare_core_pcm(ff, data, pcm, len(units) * distance * 512,
                                         ['FL', 'FR'], f'{rate} Hz, {distance} fragments')
                stereo += main
                if rate == 48000 and distance in (2, 4):
                    wire = worker(tool, 'dts-compatible', source, options=('--presentation', '0', '--chunk-frames', '63'))
                    reference = subprocess.check_output([*ff, '-f', 'dts', '-i', 'pipe:0', '-c:a', 'copy',
                                                         '-f', 'spdif', 'pipe:1'], input=data)
                    if wire != reference or len(wire) != len(units) * distance * 512 * 4:
                        raise AssertionError(f'IEC mismatch for {distance} fragments')
                    transmitted += len(wire)
        data = (root / 'core-span-51.dts').read_bytes()
        units = core_frames(data)
        source = b''.join(piece for c in units for piece in split_core(c, 8, channels=6, inherit=True))
        pcm, _ = worker(tool, 'dts-core', source, 'decode')
        main, lfe, peak = compare_core_pcm(ff, data, pcm, len(units) * 4096,
                                      ['FL', 'FR', 'FC', 'LFE', 'Ls', 'Rs'], '5.1, 8 fragments')
    print(f'Split Core: {stereo} stereo and {main} surround primary samples exact, '
          f'{lfe} LFE samples with peak difference {peak:g} Q23 units, {transmitted} IEC bytes exact')


LAYOUTS = {'mono': ['FC'], 'stereo': ['FL', 'FR'], 'quad(side)': ['FL', 'FR', 'Ls', 'Rs'],
           '5.0(side)': ['FL', 'FR', 'FC', 'Ls', 'Rs'], '5.1(side)': ['FL', 'FR', 'FC', 'LFE', 'Ls', 'Rs']}


def compare(tool, ffmpeg):
    ff = [ffmpeg, '-nostdin', '-v', 'error']
    frames = 512 * 16
    signal_samples, sub_samples, mono_samples, peak = 0, 0, 0, 0
    bursts, transmitted = 0, 0
    for rate in (32000, 44100, 48000):
        for kbps in (768, 1509):
            for roles in LAYOUTS.values():
                count = len(roles)
                label = f'{rate} Hz {kbps} kbit/s {roles}'
                data = encode(ff, 'dts', rate, count, frames, kbps)
                if count == 2:
                    mono_samples += dual_mono(tool, ff, data, rate)
                raw, info = worker(tool, 'dts-core', data, 'decode')
                if (info['sample_rate'], info['frames'], info['speakers']) != (rate, frames, roles):
                    raise AssertionError(f'{label}: {info}')
                size = in_asset(tool, ff, data, rate, count, raw)
                bursts += bool(size)
                transmitted += size
                main, lfe, error = compare_core_pcm(ff, data, raw, frames, roles, label)
                signal_samples += main
                sub_samples += lfe
                peak = max(peak, error)
    print(f'30 streams, {signal_samples} primary samples exact, '
          f'{sub_samples} LFE samples with peak difference {peak:g} Q23 units')
    print(f'6 dual-mono streams, {mono_samples} selected A+B samples exact')
    print(f'30 in-asset Core streams matched separate PCM, {bursts} IEC streams, {transmitted} bytes exact')


def predictors(unit):
    """Read PMODE/PVQ in the single subframe emitted by the DCA encoder."""
    crc = 16 if unit[4] & 2 else 0
    pos = 104 + crc

    def take(n):
        nonlocal pos
        pos += n
        return get_bits(unit, pos - n, n)

    if take(4):
        raise AssertionError("prediction coverage requires single-subframe AUs")
    channels = take(3) + 1
    bands = [take(5) + 2 for _ in range(channels)]
    pos += channels * (5 + 3 + 2 + 3 + 3)  # VQ start, joint, transient, scale, allocation
    widths = (1, 2, 2, 2, 2, 3, 3, 3, 3, 3)
    adjustments = sum(take(w) != (1 << w) - 1 for w in widths for _ in bands)
    pos += 2 * adjustments + crc + 5  # scales, optional CRC, subsubframes and partial count
    count = sum(bin(take(n)).count('1') for n in bands)
    return [take(12) for _ in range(count)]


def compare_clocks(tool, ffmpeg):
    """Keep encoded frame size constant while varying rate, layout and prediction."""
    ff = [ffmpeg, '-nostdin', '-v', 'error', '-xerror']
    frames = 10 * 512
    main = sub = active = uses = peak = 0
    indices = set()
    predictive = {}
    for rate in (8000, 11025, 12000, 16000, 22050, 24000, 32000, 44100, 48000):
        for layout, roles in LAYOUTS.items():
            # Channel-specific tones and sparse impulses. Keep the 51 Hz probe continuous.
            signal = bytearray()
            for t in range(frames):
                for ch, hz in enumerate((319, 509, 223, 51, 701, 877)[:len(roles)]):
                    x = (.23*math.sin(2*math.pi*t*hz/rate + .21*ch)
                         + .07*math.cos(2*math.pi*t*(hz*1.37)/rate)) * (.86 + .12*math.sin(t/604))
                    if ch != 3 and t % 1536 == 1031 + ch*41:
                        x += .19
                    signal.extend(struct.pack('<i', int(x * 2**31)))
            for enabled in (0, 1):
                label = f'{rate} Hz {layout} ADPCM={enabled}'
                data = subprocess.check_output([*ff, '-f', 's32le', '-ar', str(rate), '-ch_layout', layout,
                                                '-i', 'pipe:0', '-c:a', 'dca', '-strict', '-2', '-dca_adpcm',
                                                str(enabled), '-b:a', str(24*rate), '-f', 'dts', 'pipe:1'], input=signal)
                units = core_frames(data)
                if enabled and layout == 'stereo':
                    predictive[rate] = units
                words = [predictors(unit) for unit in units]
                if len(words) != 10 or any(words) != bool(enabled):
                    raise AssertionError(f'{label}: missing expected predictor coverage')
                for row in words:
                    active += bool(row)
                    uses += len(row)
                    indices.update(row)
                pcm, info = worker(tool, 'dts-core', data, 'decode')
                if (info['sample_rate'], info['frames'], info['speakers']) != (rate, frames, roles):
                    raise AssertionError(f'{label}: {info}')
                a, b, err = compare_core_pcm(ff, data, pcm, frames, roles, label)
                main += a
                sub += b
                peak = max(peak, err)
    print(f'Core clocks: {active} predictive AUs, {uses} predictor uses, {len(indices)} distinct indices, '
          f'{main} primary samples exact, {sub} LFE samples with peak difference {peak:g} Q23 units')
    return predictive


def stereo_noise(frames, seed):
    """Three-tap filtered noise in interleaved signed 32-bit stereo."""
    rng = random.Random(seed)
    noise = [rng.randrange(-65536, 65536) for _ in range(2 * (frames + 2))]
    return [(a + 2*b + c) * 1024 for a, b, c in zip(noise, noise[2:], noise[4:])]


def packet_reference(ff, packets, rate, channels, *, fixed=True):
    # The raw DTS parser combines a normal AU with libdcaenc's FTYPE=0
    # flush. Preserve the encoder boundaries in one Matroska block per AU.
    track = mkv_audio(b'A_DTS', channels=channels, rate=rate)
    blocks = [(1, round(i * 512000 / rate), packet, 0) for i, packet in enumerate(packets)]
    options = ['-flags', '+bitexact'] if fixed else ['-cpuflags', '0']
    pcm = subprocess.check_output([*ff, *options, '-fflags', '+noparse+nofillin',
                                   '-f', 'matroska', '-i', 'pipe:0', '-f', 'f32le', 'pipe:1'],
                                  input=matroska_tracks([track], blocks))
    if len(pcm) != len(packets) * 512 * channels * 4:
        raise AssertionError(f'{rate} Hz: incomplete packetized Core reference')
    return pcm


def load_dcaenc(library):
    lib = ct.CDLL(str(library.resolve()))
    ctx, octets = ct.c_void_p, ct.POINTER(ct.c_uint8)
    lib.dcaenc_create.argtypes = [ct.c_int] * 4
    lib.dcaenc_create.restype = ctx
    lib.dcaenc_input_size.argtypes = lib.dcaenc_output_size.argtypes = [ctx]
    lib.dcaenc_convert_s32.argtypes = [ctx, ct.POINTER(ct.c_int32), octets]
    lib.dcaenc_destroy.argtypes = [ctx, octets]
    lib.dcaenc_channel_config_to_count.argtypes = [ct.c_int]
    return lib


def encode_dcaenc(lib, rate, flags, mode, bitrate, signal, *, flush=True, observe=None):
    handle = lib.dcaenc_create(rate, mode, bitrate, flags)
    if not handle:
        raise ValueError(f'libdcaenc rejected rate={rate}, mode={mode}, flags={flags}')
    packets = []
    try:
        channels = lib.dcaenc_channel_config_to_count(mode) + bool(flags & 4)
        size = 512 * channels
        if lib.dcaenc_input_size(handle) != 512 or len(signal) % size:
            raise ValueError('expected complete 512-frame encoder input blocks')
        output = (ct.c_uint8 * lib.dcaenc_output_size(handle))()
        block = ct.c_int32 * size
        samples = signal if flush else signal + [0] * size
        for pos in range(0, len(samples), size):
            written = lib.dcaenc_convert_s32(handle, block(*samples[pos:pos+size]), output)
            if written != len(output):
                raise ValueError('libdcaenc returned a short frame')
            if observe is not None:
                observe(handle)
            packets.append(bytes(output))
    finally:
        written = lib.dcaenc_destroy(handle, output if flush and packets else None)
    if flush:
        if written != len(output):
            raise ValueError('missing libdcaenc flush frame')
        packets.append(bytes(output))
    if (flags & 3) == 2 and any((p[7] & 15) * 4 + (p[8] >> 6) != mode or p[12] & 0x30 for p in packets):
        raise AssertionError('expected the selected AMODE and clear SUMF/SUMS')
    return packets


def compare_dcaenc(tool, library, ffmpeg, predictive):
    """libdcaenc v3 accepts precomputed M/S in mode 3 and can emit a full flush AU."""
    lib = load_dcaenc(library)
    # Independent, band-limited stereo with nonzero samples in the final
    # window. Both transformations are exact on these signed integers.
    lr = stereo_noise(8 * 512, 2026)
    ms = [v for left, right in zip(lr[::2], lr[1::2]) for v in ((left + right) // 2, (left - right) // 2)]

    def encode_pair(rate, flags, mode, flush, *, bitrate=1411200, signal=ms):
        return encode_dcaenc(lib, rate, flags, mode, bitrate, signal, flush=flush)

    def read(packets, rate, mode='dts-core'):
        raw, info = worker(tool, mode, b''.join(packets), 'decode')
        if info['frames'] != 512 * len(packets) or info['sample_rate'] != rate or info['speakers'] != ['FL', 'FR']:
            raise AssertionError(info)
        return raw

    for rate in (32000, 44100, 48000):
        for flags in (2, 10):  # BE16 with each reconstruction filter.
            stereo = encode_pair(rate, flags, 2, True)
            matrix = encode_pair(rate, flags, 3, True)
            direct = read(stereo, rate)
            restored = read(matrix, rate)
            for mode, expected in ((2, direct), (3, restored)):
                if expected != read(encode_pair(rate, flags, mode, False), rate):
                    raise AssertionError('flush AU differs from a final zero-input window')
            # The analysis/synthesis pair delays the waveform by exactly one AU.
            snr = []
            for raw, source in ((direct, ms), (restored, lr)):
                decoded = struct.unpack(f'<{len(lr)}f', raw[512*2*4:])
                for ch in (0, 1):
                    want = source[ch::2]
                    energy = sum(x*x for x in want)
                    error = sum((x - y * 2**31)**2 for x, y in zip(want, decoded[ch::2]))
                    if not error < energy / 1000:
                        raise AssertionError(f'{rate} Hz: wrong gain, channel or delay on channel {ch}')
                    snr.append(10 * math.log10(energy / error) if error else math.inf)

            # Preserve every encoder AU. The control stream signals the
            # same transitions through SUMF on a fixed AMODE 2 carrier.
            splice, control = [], []
            for i, (a, b) in enumerate(zip(stereo, matrix)):
                if a[:8] != b[:8] or a[8] ^ b[8] != 0x40 or a[9:] != b[9:]:
                    raise AssertionError('the two encoder passes differ outside AMODE')
                paired = i % 4 >= 2
                splice.append(b if paired else a)
                control.append(a[:12] + bytes([a[12] | 0x20]) + a[13:] if paired else a)
            reference = read(control, rate)
            for profile in ('dts-core', 'dts-native-auto'):
                if read(splice, rate, profile) != reference:
                    raise AssertionError(f'{profile}: AMODE change disagrees with SUMF')
            print(f'libdcaenc: {rate} Hz, FILTS={flags >> 3}, minimum SNR {min(snr):.2f} dB, '
                  f'{len(splice)} AUs, flush and stereo switching exact')

    if not predictive:
        return
    ff = [ffmpeg, '-nostdin', '-v', 'error', '-xerror']
    dual = stereo_noise(10 * 512, 202610)
    values = switches = 0
    for rate, adpcm in predictive.items():
        for filt in (0, 8):
            # A normal zero-input AU emits the same delayed PCM as the
            # terminal AU, without relying on the raw demuxer's end framing.
            for packing in range(4):  # 16/14 bits, little/big endian
                flags = filt | packing
                bitrate = rate * (32 if packing & 1 else 28)
                raw = encode_pair(rate, flags, 1, True, bitrate=bitrate, signal=dual)
                zero = encode_pair(rate, flags, 1, False, bitrate=bitrate, signal=dual)
                order = 'big' if packing & 2 else 'little'
                shift = 4 if packing & 1 else 10  # FTYPE and SHORT in the third packed word.
                types = [(int.from_bytes(seq[-1][4:6], order) >> shift) & 63 for seq in (raw, zero)]
                if types != [31, 63]:
                    raise AssertionError(f'{rate} Hz, flags={flags}: expected a terminal and a regular AU')
                fixed = packet_reference(ff, raw, rate, 2)
                if fixed != decode_pair(ff, b''.join(zero)):
                    raise AssertionError(f'{rate} Hz, flags={flags}: terminal and zero-input references differ')
                values += check_dual(tool, rate, b''.join(raw), fixed, tail=True)

            # Same encoded subbands, distinct speaker-domain histories.
            # Keep both encoders' original AUs, including the filter choice.
            sequences = []
            for mode in (2, 3):
                prefix = encode_pair(rate, filt | 2, mode, True, bitrate=24 * rate)
                sequences.append(prefix[:3] + adpcm[4:6] + prefix[5:7] + adpcm[7:])
            control, matrix = sequences
            reference = decode_pair(ff, b''.join(control))
            if read(control, rate) != reference:
                raise AssertionError(f'{rate} Hz: direct-channel synthesis differs at encoder boundary')
            decoded = read(matrix, rate)
            frame_bytes = 2 * 4
            window = 512 * frame_bytes
            for i in (3, 7):
                if not (matrix[i][10] & 1 and predictors(matrix[i])):
                    raise AssertionError(f'{rate} Hz: expected a history-dependent ADPCM frame')
                a, b, c = i * window, (i + 1) * window, (i + 2) * window
                cold = decode_pair(ff, b''.join(matrix[i:i+2]))
                if len(cold) != 2 * window or cold[window:] == reference[b:c]:
                    raise AssertionError(f'{rate} Hz: ADPCM control does not depend on its previous AU')
                # The 512-tap filter advances 32 frames per synthesis step.
                # Only the first 480 frames still include old speaker history.
                settled = b - 32 * frame_bytes
                if decoded[a:settled] == reference[a:settled] or decoded[settled:c] != reference[settled:c]:
                    raise AssertionError(f'{rate} Hz, filter={filt}: wrong M/S history at AU {i}')
                switches += 1
    print(f'libdcaenc: {values} native dual-mono samples exact, {switches} predictive M/S boundaries')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tool', type=Path)
    parser.add_argument('--ffmpeg', default='ffmpeg')
    parser.add_argument('--fixture', type=Path, help='ooa_dts_host_fixture for split Core checks')
    parser.add_argument('--libdcaenc', type=Path, help='optional libdcaenc v3 shared library')
    parser.add_argument('--all-clocks', action='store_true',
                        help='compare all Core rates and ADPCM, plus native packing and switches with --libdcaenc')
    args = parser.parse_args()
    compare(args.tool, args.ffmpeg)
    predictive = compare_clocks(args.tool, args.ffmpeg) if args.all_clocks else {}
    if args.fixture:
        compare_spans(args.tool, args.ffmpeg, args.fixture)
    if args.libdcaenc:
        compare_dcaenc(args.tool, args.libdcaenc, args.ffmpeg, predictive)
