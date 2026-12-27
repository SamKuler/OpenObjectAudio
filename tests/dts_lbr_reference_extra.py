# SPDX-License-Identifier: Apache-2.0
"""DTS Express cross-frame tonal envelopes, embedded stereo and partial-mono gain groups."""
import argparse
from array import array
import math
from pathlib import Path
import subprocess
import sys
import tempfile

from dts_express import run, wrap
from dts_lbr_short_grid import SILENCE, add_impulse, balance_cases, balance_image, envelope, reference
from fixtures.dts_lbr_residual import chunk, le

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
from verify_audio import FloatWave  # noqa: E402

RATES = {8000: 0, 12000: 10, 16000: 1, 22050: 5, 24000: 11, 32000: 2, 44100: 6, 48000: 12}
STEREO = ['FL', 'FR']
BED = ['FL', 'FR', 'FC', 'Ls', 'Rs']
SURROUND = ['FL', 'FR', 'FC', 'LFE', 'Ls', 'Rs']


def planes(raw, count):
    values = array('f', raw)
    if sys.byteorder == 'big':
        values.byteswap()
    return [values[ch::count] for ch in range(count)]


def decode(tool, ffmpeg, data, rate, speakers, frames, mode='dts-express'):
    info, pcm = run(tool, data, mode)
    count = len(speakers)
    profile = 'native_express_stereo' if mode == 'dts-express-stereo' else 'native_express'
    assert info['backend_profile'] == profile and not info['fallback_units'], info
    assert info['access_units'] == len(data) // 4096, info
    assert info['speakers'] == speakers and info['channels'] == count, info
    assert info['sample_rate'] == rate and info['frames'] == frames, info
    with tempfile.TemporaryDirectory() as directory:
        path = Path(directory) / 'reference.wav'
        subprocess.run([ffmpeg, '-v', 'error', '-xerror', '-nostdin', '-f', 'dts', '-i', 'pipe:0',
                        '-c:a', 'pcm_f32le', path], input=data, check=True)
        with FloatWave(path) as wave:
            assert (wave.sample_rate, wave.channels, wave.frames) == (rate, count, frames)
            # Plain stereo WAVE may omit the mask. The other two layouts use side surrounds.
            assert wave.channel_mask in {2: (None, 3), 5: (0x607,), 6: (0x60f,)}[count]
            return pcm, planes(pcm, count), planes(wave.read(frames), count)


def snr(actual, expected):
    assert len(actual) == len(expected)
    power = sum(y * y for y in expected)
    error = sum((x - y) ** 2 for x, y in zip(actual, expected))
    assert power > 0
    return 10 * math.log10(power / error) if error else math.inf


def tones(au, embedded, split):
    # Table 9-17. One tone in the last slot of each group, longest first.
    # Frequencies 65, 49, 33, 21 and 13 all have fractional-bin offsets.
    if au >= 8:
        return b''  # Keep decoding two AUs of envelopes and one AU of silence.
    skip = ('011010', '1010', '10', '1', '1')
    step = ('0100010110', '001101011', '01011011', '01001101', '01111101')
    phase = ('01', '00', '1000', '1011', '101010', '10100', '1001', '11')
    scales = ''.join(le(37 + (au + i) % 3, 6) for i in range(6))
    groups = []
    for group in range(5):
        # Rotate the primary among the original five channels. The embedded
        # pair receives only secondary contributions with dAmp=1 and all dPh.
        lead = 2 + (au + group) % 5
        first = 0 if embedded else 2
        bits = skip[group] * (2**group - 1) + step[group]
        bits += le(lead - first, 3) + '000' + le((2 * au + group) % 8, 3)
        for ch in range(first, 7):
            if ch != lead:
                bits += '100' + phase[(au + 2 * ch + group) % 8]
        groups.append(bits + skip[group])
    if split:
        return chunk(14, scales) + b''.join(chunk(21 - i, g) for i, g in enumerate(groups))
    return chunk(22, scales + ''.join(groups))


def tonal_stream(rate, embedded, split=False, *, bandwidth=0x14, continuation=False):
    ecs = chunk(11, '0' * 14) if embedded else b''
    data = b''
    for au in range(11):
        bass = b''
        if rate == 48000 and bandwidth == 0x14:
            # Alternate the 16-bit sign-magnitude predictor at every AU boundary.
            period = (4, 3, 3, 4, 3, 3, 12, 11, 11, 12, 11, 11, 4, 3, 12, 11)
            bass = chunk(10, le(4096 | ((au % 2) << 15), 16) + le(52, 8)
                         + ''.join(le(code, 4) for code in period) * 4)
        residual = b''
        if bandwidth in (4, 12) and au < 8:
            # Place a positive impulse at the end of FL band 0 and a negative
            # one at the start of FR band 1. The embedded pair is tonal only.
            high = le(0x90, 8) + le(8, 4) * 64
            high += '0' * 8 + '1' + '0' * 127 + '11' + SILENCE
            high += '0' * 8 + SILENCE + '110' + '0' * 127 + envelope(46) * 4
            residual = chunk(64 + int(embedded), high)
        data += wrap(ecs + bass + residual + tones(au, embedded, split), groups=15 if bass else 7,
                     flags=bandwidth | (0x20 if embedded else 0), depth=16, bitrate=448000,
                     sample_code=RATES[rate], static=not continuation or au == 0,
                     init=(2, 1, 0 if continuation else 1)[au % 3])
    return data


def frame_size(rate):
    return 1024 if rate < 16000 else 2048 if rate < 32000 else 4096


def cross_frame(tool, ffmpeg, pdf):
    if pdf:
        from fixtures.dts_lbr_tonal_reference import check_tones, measure_window, read_tables
        tables = read_tables(pdf)
        extended_tones(tool, tables)
        sustained_balance(tool, ffmpeg, tables)
    for rate in RATES:
        size = frame_size(rate)
        if pdf:
            measured = measure_window(ffmpeg, RATES[rate], size // 32, tables)
        bed = SURROUND if rate == 48000 else BED
        direct = tonal_stream(rate, False)
        mix = tonal_stream(rate, True)
        original = run(tool, mix)[1]
        for data, mode, speakers in ((direct, 'dts-express', bed), (mix, 'dts-express-stereo', STEREO)):
            pcm, actual, other = decode(tool, ffmpeg, data, rate, speakers, 11 * size, mode)
            if speakers == bed:
                assert original == pcm
            assert run(tool, tonal_stream(rate, speakers == STEREO, split=True), mode)[1] == pcm
            scores = [snr(x, y) for x, y in zip(actual, other)]
            threshold = {1024: 31, 2048: 37, 4096: 44}[size]
            assert all(s >= threshold for s in scores), (rate, speakers, scores)
            if 'LFE' in speakers:
                assert scores[speakers.index('LFE')] > 54
            for role, plane in zip(speakers, actual):
                if role != 'LFE':
                    assert any(plane[9 * size:10 * size]) and not any(plane[10 * size:])
            print(f'{rate} Hz {mode}: {len(pcm) // 4} samples, SNR {min(scores):.2f}..{max(scores):.2f} dB')
            if pdf:
                mains = [i for i, role in enumerate(speakers) if role != 'LFE']
                check_tones(tables, measured, size // 32, speakers == STEREO,
                            [actual[i] for i in mains], [other[i] for i in mains])


def extended_tones(tool, tables):
    from fixtures.dts_lbr_tonal_reference import events, inverse, overlap, synthesis_window

    # E.2.2.3.2. A 128 ms AU contains 32 output blocks, irrespective of
    # the coded bandwidth. Compute every sample on the output clock.
    for rate, bandwidth in ((12000, 4), (12000, 12), (24000, 4), (24000, 12), (48000, 4), (48000, 12)):
        size = rate * 128 // 1000
        n = size // 32
        data = tonal_stream(rate, True, split=True, bandwidth=bandwidth, continuation=True)
        for mode, speakers in (('dts-express', BED), ('dts-express-stereo', STEREO)):
            embedded = speakers == STEREO
            meta, raw = run(tool, data, mode)
            assert meta['sample_rate'] == rate and meta['frames'] == 11 * size and meta['speakers'] == speakers
            assert not meta['fallback_units'] and meta['access_units'] == 11
            blocks = inverse(tables, n, events(embedded), len(speakers), 11, tables[0])
            expected = overlap(blocks, synthesis_window(tables, n))
            if not embedded:
                # Equal output clocks with different coded bandwidths have
                # different residual normalization, even for the lowest bands.
                bands = (rate // 1000) * (2 if bandwidth == 4 else 1) // 3
                amplitude = 0.645 * 2 ** (46 / 2 - 1.75)
                for au in range(8):
                    add_impulse(expected[0], 0, au * 128 + 127, amplitude, bands, n)
                    add_impulse(expected[1], 1, au * 128, -amplitude, bands, n)
            scores = [snr(x, y) for x, y in zip(planes(raw, len(speakers)), expected)]
            assert all(s > 130 for s in scores), (rate, bandwidth, mode, scores)
            # Compare to the same presentation with sync words throughout.
            synced = tonal_stream(rate, embedded, bandwidth=bandwidth)
            assert run(tool, synced, mode)[1] == raw
            # AU 8 has no sync or new tones. Its output contains two tails.
            assert run(tool, data, mode, preroll=8)[1] == raw[8 * size * len(speakers) * 4:]
            print(f'{rate} Hz flags={bandwidth:#04x} {mode}: {len(raw) // 4} extended samples, '
                  f'minimum direct SNR {min(scores):.2f} dB')


def sustained_payload(pulses):
    # 500 Hz bands, profile 0xe0. Pack band 4 with three base-5 digits
    # per word. The other bands through 27 carry explicit zero samples.
    five = '0' + le(62, 7) * 43
    three = '0' + le(121, 8) * 26
    digits = [2 + 2 * int(x) for x in pulses] + [2]
    active = '0' + ''.join(le(25 * a + 5 * b + c, 7)
                           for a, b, c in zip(digits[::3], digits[1::3], digits[2::3]))
    independent = ('0' * 8 + five * 2) * 2
    high = le(0xe0, 8) + le(8, 4) * 64 + independent + envelope(12) * 4 + '0' * 24
    first = le(8, 4) * 16 + independent + '0' * 8
    first += '1' * 8 + le(0x96, 8) + active + '1' * 8 + '0' * 8 + five
    second = '0' * 16
    for b in range(6, 28):  # End at the 14 kHz split, leaving 28..31 unallocated.
        detail = 8 if b < 12 else 8 * (32 - 12) if b == 12 else 0
        second += le(b, 5) + '1' * detail + '0' * 8 + (five if b == 6 else three)
    return chunk(64, high) + chunk(80, first) + chunk(96, second)


def sustained_balance(tool, ffmpeg, tables):
    import numpy as np
    from fixtures.dts_lbr_tonal_reference import overlap, polynomial_window, synthesis_window

    cases = balance_cases() + [(0, 1.)]
    grid = envelope(12) * 4 + envelope(24) + envelope(0) * 6 + '11' * 28
    controls = [chunk(48, grid + balance_image(code, 32)) for code, _ in cases]
    pulses = np.zeros(128)
    pulses[[0, 8, 24, 40, 57, 78, 96, 113, 127]] = [1, -1, -1, 1, 1, -1, -1, 1, 1]
    # The right channel changes sign every time a 16-sample MS bit is set.
    # The left interpolates from the previous frame's final balance.
    gains = np.array([1.] + [gain for _, gain in cases])
    t = np.arange(128)
    left = gains[:-1, None] + np.diff(gains)[:, None] * np.minimum(t / 32, 1)
    right = np.broadcast_to(1 - 2 * ((0x96 >> (t // 16)) & 1), left.shape)
    values = (np.stack((left, right)) * pulses * 0.875 * 2**10.25).reshape(2, -1)
    windows = np.lib.stride_tricks.sliding_window_view(np.pad(values, ((0, 0), (4, 0))), 8, axis=1)
    w = polynomial_window(4, 0.5)
    basis = np.cos(np.pi / 4 * np.outer(np.arange(8) + 2.5, np.arange(4) + 0.5))
    short = (windows[:, ::4] * np.r_[w, w[::-1]]) @ basis
    for rate, flags, n in ((32000, 0x14, 128), (48000, 4, 192)):
        native, external = [], []
        size = 32 * n
        frames = len(cases) * size
        for sign in (1, -1, 0):
            payload = sustained_payload(sign * pulses)
            data = b''.join(wrap(image + payload, groups=2, flags=flags, sample_code=RATES[rate],
                                 bitrate=256000, static=i == 0, init=2 if not i else (1 if n == 128 else i % 2))
                            for i, image in enumerate(controls))
            if n == 128:
                _, actual, other = decode(tool, ffmpeg, data, rate, STEREO, frames)
                external.append(np.asarray(other, dtype=float))
            else:
                meta, raw = run(tool, data)
                assert meta['frames'] == frames and meta['sample_rate'] == rate
                assert meta['speakers'] == STEREO and not meta['fallback_units']
                actual = planes(raw, 2)
                if sign == 1:
                    assert run(tool, data, preroll=32)[1] == raw[32 * size * 8:]
            native.append(np.asarray(actual, dtype=float))

        # Project only the four spectral lines of band 4. The half-difference
        # cancels substitution noise even when it depends on absolute amplitude.
        phase = np.pi / n * np.outer(np.arange(4) + 16.5, np.arange(2 * n) + 0.5 + n / 2)
        blocks = (short @ np.cos(phase)) * 2**-24 / np.sqrt(32)

        def scores(outputs, window):
            expected = overlap(blocks, window)
            pos, neg, zero = outputs
            error = np.stack((pos - zero, (pos - neg) / 2)) - expected
            ratio = (expected**2).sum(axis=1) / (error**2).sum(axis=2)
            return 10 * np.log10(ratio.min(axis=1))

        direct = scores(native, synthesis_window(tables, n))
        assert min(direct) > 130, (rate, direct)
        print(f'{rate} Hz 32 bands: {native[0].size} samples, zero / opposite SNR '
              f'{direct[0]:.2f} / {direct[1]:.2f} dB')
        if external:
            diagnostic = scores(external, polynomial_window(n, n / 1536))
            print(f'  FFmpeg offset, zero / opposite SNR {diagnostic[0]:.2f} / {diagnostic[1]:.2f} dB')


def mono_split(rate):
    # Table 9-20. The coded and output clocks have equal subband widths.
    return 4000 * (frame_size(rate) // 128) // rate


def balance_stream(rate, band, flip):
    # Eight coded bands. Only the primary carries bands 4..7. Keep the first
    # group's (0,6) codes fixed. Swap only the second group's two 4-knot sets.
    low_channels = 2 if mono_split(rate) == 4 else 1
    mask = '0' * 8
    grid = envelope(46) * (2 * low_channels + 2) + '11' * 4
    flat, boost = '01' * 4, '001100010' * 4
    grid += '0' * 8 + flat + boost + (boost + flat if flip else flat + boost)
    high = le(0x90, 8) + le(8, 4) * 64 + (mask + SILENCE * 2) * 2 + envelope(46) * 4 + '0' * 16

    def samples(b):
        pulse = '1' + '0' * 80 + '11' + '0' * 47
        # The final all-zero TS2 band can end exactly on a byte boundary.
        # Pack zero in groups of five to avoid a short Huffman lookahead.
        zero = '0' + le(121, 8) * 26 if b == 7 else SILENCE
        return '1' * 8 + mask + (pulse if b == band else zero)

    first = le(8, 4) * 16 + (mask + SILENCE * low_channels) * 2 + '0' * 8 + samples(4) + samples(5)
    second = le(6, 3) + samples(6) + le(7, 3) + samples(7)
    payload = chunk(48, grid) + chunk(64, high) + chunk(80, first) + chunk(96, second)
    flags = {1024: 0x14, 2048: 0x08, 4096: 0x10}[frame_size(rate)]
    return wrap(payload, groups=2, sample_code=RATES[rate], flags=flags, bitrate=64000) * 3


def partial_mono(tool, ffmpeg):
    def ratio(planes):
        left, right = (math.hypot(*plane) for plane in planes)
        return left / right

    def identical(x, y):
        return all(a.tobytes() == b.tobytes() for a, b in zip(x, y))

    # Table 9-23 starts at band 2. FFmpeg 9.1 starts at the 2 kHz split
    # and therefore reads just one group at 8, 16 and 32 kHz.
    gain = 2**1.25
    for band in range(4, 8):
        # Band 7 lies one third of the way from the last available Grid 1
        # centre (6) to the next (9). The latter has no coded envelope.
        scale = 46 if band < 7 else 46 * 85 // 128
        for rate in RATES:
            size = frame_size(rate)
            _, a, ref_a = decode(tool, ffmpeg, balance_stream(rate, band, False), rate, STEREO, 3 * size)
            _, b, ref_b = decode(tool, ffmpeg, balance_stream(rate, band, True), rate, STEREO, 3 * size)
            native_group = (band - 2) // 4
            external_group = (band - mono_split(rate)) // 4
            assert identical(a, b) == (native_group == 0), (rate, band)
            assert identical(ref_a, ref_b) == (external_group == 0), (rate, band)
            pulse = reference([(80, 0, 46)] * (band - 2) + [(80, 1, scale)], 8, repeats=3, lines=size // 32)
            boosted = [x * gain for x in pulse]
            groups = ((pulse, boosted), (boosted, pulse))
            # Both encodings must match the complete pulse response, not
            # just the measured level ratio in the active band.
            minima = []
            for baseline, changed, group, threshold in (
                    (a, b, native_group, 110), (ref_a, ref_b, external_group, {1024: 31, 2048: 37, 4096: 40}[size])):
                worst = min(snr(planes[ch], groups[index][ch])
                            for planes, index in ((baseline, 0), (changed, group)) for ch in range(2))
                assert worst > threshold, (rate, band, group, worst)
                minima.append(worst)
            scores = [snr(x, y) for x, y in zip(b, ref_b)]
            print(f'{rate} Hz band {band}: L/R {ratio(a):.6f} -> {ratio(b):.6f}, '
                  f'FFmpeg {ratio(ref_a):.6f} -> {ratio(ref_b):.6f}, '
                  f'OOA/FFmpeg SNR {scores[0]:.2f}, {scores[1]:.2f} dB, '
                  f'direct SNR {minima[0]:.2f}, {minima[1]:.2f} dB')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tool')
    parser.add_argument('--ffmpeg', default='ffmpeg')
    parser.add_argument('--etsi-pdf', type=Path, help='TS 102 114 V1.6.1 direct PCM check (NumPy, pdftotext)')
    args = parser.parse_args()
    cross_frame(args.tool, args.ffmpeg, args.etsi_pdf)
    partial_mono(args.tool, args.ffmpeg)
