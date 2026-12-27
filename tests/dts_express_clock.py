# SPDX-License-Identifier: Apache-2.0
"""Compare a two-substream 128 ms ExSS mix with direct transforms and a single offline FIR."""
import argparse
from contextlib import ExitStack, nullcontext
from functools import lru_cache
from itertools import product
import json
from math import lcm
from pathlib import Path
import subprocess
import sys
import tempfile

import numpy as np

from cli_tests import wav_payload
from dts_express import run, wrap
from dts_exss_chain import substream
from dts_exss_mix import IDENTITY, lbr
from dts_lbr_short_grid import add_impulse, envelope, pulse
from fixtures.dts_embedded import RATE_FIELDS
from fixtures.dts_lbr_residual import chunk, le
from fixtures.dts_mix import Direct, Matrix, mix_au, with_timecode


# Asset 0 is in ExSS 0. Assets 8 and 9 share ExSS 1.
MASKS = (0x301, 0x301, 0x300, 0x201, 0x201, 0x301, 0x300, 0x301)
SWAP = (False, True, True, False, True, False, True, True)


@lru_cache(None)
def voice(rate, flags, offset):
    """Opposite-polarity bursts around AU boundaries, followed by a tail AU."""
    size = rate * 128 // 1000
    bands = {4: size * 2 // 3, 12: size // 3, 20: size}[flags] // 128
    expected = np.zeros((len(MASKS) * size, 2))
    parts = []
    for i in range(len(MASKS)):
        payload = b''
        if i < len(MASKS) - 1:
            # Profile 0x90, no prediction or channel coupling. Bands 0 and 1
            # have independent impulse positions on each channel.
            high = le(0x90, 8) + le(8, 4) * 64
            for band in range(2):
                high += '0' * 8
                for channel in range(2):
                    phase = i + offset + band + 2 * channel
                    pos = (127, 0, 123, 5, 63, 119, 0)[phase % 7]
                    sign = 1 if phase % 3 else -1
                    high += pulse((pos, sign, 46))
                    add_impulse(expected[:, channel], band, i * 128 + pos,
                                sign * 0.645 * 2 ** (46 / 2 - 1.75), bands, size // 32)
            payload = chunk(64, high + envelope(46) * 4 + '0' * 16)
        unit = wrap(payload, groups=2, sample_code=RATE_FIELDS[rate][0], flags=flags,
                    init=2 if not i else int(i % 2 == 0), sync_distance=2, component_bytes=512, bitrate=32000)
        parts.append(lbr(unit, distance=2))
    return parts, expected.reshape(len(MASKS), size, 2)


def convert(samples, source, output):
    """Interpolate with zeros on the common clock, then convolve and decimate."""
    common = lcm(source, output)
    up, down = common // source, common // output
    half = 40 * max(up, down)
    taps = np.sinc(2 * (11 / 24) * np.arange(-half, half + 1) / max(up, down))
    taps *= np.kaiser(len(taps), 10.06)
    # The centre need not lie on phase zero, for example at 32 -> 24 kHz.
    gain = [taps[(half + phase) % up::up].sum() for phase in range(up)]
    x = np.zeros((samples.size // 2 * up, 2))
    x[::up] = samples.reshape(-1, 2)
    y = np.stack([np.convolve(channel, taps, mode='same') for channel in x.T], axis=1)
    y /= np.tile(gain, len(x) // up)[:, None]
    return y[::down].reshape(len(samples), -1, 2)


def programme(primary, extra):
    output, source = primary[0], extra[0]
    a, bed = voice(*primary, 0)
    b, signal = voice(*extra, 1)
    c, stem = voice(*primary, 3)
    units = []
    size = bed.shape[1]
    expected = bed.copy()
    for i, mask in enumerate(MASKS):
        # Only B changes role. C's matrix keeps its own transition across
        # those swaps. Both substreams cross midnight at AU 3.
        time = ((i - 3) * 4096) % (86400 * 32000)
        lower = mix_au((a[i],), (None,), masks=(1,), clock=32000, ticks=4096, rates=(output,))
        matrix = Matrix(61, IDENTITY[::-1] if SWAP[i] else IDENTITY)
        upper = substream((b[i], c[i]), (Direct(61, secondary=False), matrix), (mask & 1, mask >> 8),
                          order=(i % 2, 1 - i % 2), clock=32000, ticks=4096, rates=(source, output))
        units.append(with_timecode(lower, time) + with_timecode(upper, time))
        if not mask & 1:
            expected[i] = 0
        # C.7 ramps are on the original output clock.
        t = np.arange(size)
        ramp = ((size - t) * SWAP[max(i - 1, 0)] + t * SWAP[i]) * 32768
        w = ((ramp + size // 2) // size)[:, None] / 32768
        expected[i] += stem[i] * (1 - w) + stem[i, :, ::-1] * w
    # B retains its residual history while inactive. Its two active
    # intervals have independent FIR boundaries.
    for start, end in ((0, 3), (5, 8)):
        expected[start:end] += convert(signal[start:end], source, output)
    return units, expected


def snapshot(reader, units, primary, extra, pcm):
    size = pcm.shape[1]
    ahead = (40 * primary + min(primary, extra) - 1) // min(primary, extra)
    reader.reset()
    offset = 0
    with ExitStack() as copies:
        for n in range(len(units) + 1):
            if n < len(units):
                data = bytearray(units[n])
                used, frame = reader.push(data)
                assert used == len(data)
                data[:] = bytes(len(data))
            else:
                frame = reader.finish()
            if not n:
                assert frame is None
                continue
            i = n - 1
            with frame:
                info, meta = frame.info(), frame.dts_info()
                assert (info.epoch, info.source_byte_offset, info.access_unit) == (reader.epoch, offset, i)
                assert (info.sample_rate, info.start_sample, info.sample_count) == (primary, i * size, size)
                assert (meta.exss_asset, meta.exss_asset_mask) == (0 if MASKS[i] & 1 else 8, MASKS[i])
                assert meta.exss_mix_lookahead_samples == (ahead if MASKS[i] & 0x100 else 0)
                np.testing.assert_array_equal(np.asarray(frame.copy().planes).T, pcm[i])
                offset += len(units[i])
            # Copy B once with an active filter and once immediately before
            # its return on an LBR continuation without a sync word.
            if n in (1, 4):
                branch = copies.enter_context(reader.clone(reader.epoch + 1))
                reader.reset()
                reader = branch
        assert reader.finish() is ooa.END


def seek(cli, root, stream, rate, pcm):
    source, ranges, wave = (root / n for n in ('mix.dts', 'ranges', 'mix.wav'))
    size = pcm.shape[1]
    cuts = [(len(pcm) * size - 73, 73), (5 * size - 29, 193), (2 * size - 13, 71), (0, 1), (5 * size - 29, 193)]
    ranges.write_text(''.join(f'{start} {n}\n' for start, n in cuts), encoding='ascii')
    source.write_bytes(stream)
    subprocess.run([cli, 'render', source, '--dts-native-mix', '--presentation', '0', '--target', '2.0',
                    '--interval', str(size), '--ranges', ranges, '--overwrite', '-o', wave],
                   check=True, stdout=subprocess.DEVNULL)
    records = list(map(json.loads, wave.with_suffix('.wav.jsonl').read_text().splitlines()))
    assert (records[0]['sample_rate'], records[0]['decoded_samples']) == (rate, len(pcm) * size)
    requests = [r for r in records if r['type'] == 'range']
    assert [(r['start'], r['count']) for r in requests] == cuts
    # finish() releases the final AU from the penultimate checkpoint.
    assert [r['checkpoint_frame'] for r in requests] == [min(a // size, len(pcm) - 2) * size for a, _ in cuts]
    selected = np.concatenate([pcm.reshape(-1, 2)[a:a + n] for a, n in cuts])
    np.testing.assert_array_equal(np.frombuffer(wav_payload(wave), '<f4'), selected.flatten())
    return selected.size


def check(args, root, reader, primary, extra):
    units, expected = programme(primary, extra)
    stream = b''.join(units)
    options = ('--presentation', '0')
    info, raw = run(args.tool, stream, 'dts-mix', options=options)
    assert info['sample_rate'] == primary[0] and info['speakers'] == ['FL', 'FR'] and not info['fallback_units']
    pcm = np.frombuffer(raw, '<f4').reshape(expected.shape)
    error = pcm - expected
    snr = 10 * np.log10(np.sum(expected**2, axis=(0, 1)) / np.sum(error**2, axis=(0, 1)))
    assert min(snr) > 130, (primary, extra, snr)
    _, tail = run(args.tool, stream, 'dts-mix', options=options, preroll=5)
    assert tail == pcm[5:].tobytes()
    report = dict(primary=primary, extra=extra, samples=pcm.size, snr=snr.tolist(),
                  peak=float(np.max(np.abs(error))), preroll=len(tail) // 4)
    if reader:
        snapshot(reader, units, primary[0], extra[0], pcm)
        report['host'] = pcm.size
    if args.cli:
        report['ranges'] = seek(args.cli, root, stream, primary[0], pcm)
    print(json.dumps(report), flush=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tool', type=Path)
    parser.add_argument('--library', type=Path)
    parser.add_argument('--cli', type=Path)
    args = parser.parse_args()
    host = nullcontext(None)
    if args.library:
        from python_wrapper_tests import preload_sanitizer
        preload_sanitizer(str(args.library))
        sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'python'))
        import ooa
        host = ooa.Library(args.library).dts_reader(input_mode='access_unit', presentation='native_exss_mix_v1',
                                                   exss_presentation=0, exss_mix_resample=True)
    with host as reader, tempfile.TemporaryDirectory() as directory:
        for rate, other, flags in product((8000, 16000, 32000), (12000, 24000, 48000), (4, 12)):
            for pair in (((rate, 20), (other, flags)), ((other, flags), (rate, 20))):
                check(args, Path(directory), reader, *pair)
