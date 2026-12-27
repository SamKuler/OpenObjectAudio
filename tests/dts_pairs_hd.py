# SPDX-License-Identifier: Apache-2.0
"""Compare untouched libdcaenc stereo AUs with authored XLL and HRA components."""
import argparse
import json
from pathlib import Path
import subprocess
import tempfile

import numpy as np

from dts_core_layouts import pair_planes
from dts_core_reference import decode_pair, encode_dcaenc, load_dcaenc, stereo_noise
from dts_corpus import protected
from dts_xxch_reference_extensions import block, byte_pack, coding, pulse, set_header
from fixtures.dts_embedded import RATE_FIELDS, bits, layers, multiplex, packet
from streams_oracle import worker
from verify_audio import FloatWave


def native(tool, mode, aus, rate, speakers, master, start=0, fallback=0):
    result, info = worker(tool, mode, b''.join(aus), 'decode', options=('--preroll', str(start)))
    first = start * len(master) // len(aus)
    assert (info['speakers'], info['sample_rate'], info['frames'], info['fallback_units'],
            info['preroll_units']) == (speakers, rate, len(master) - first, fallback, start), info
    expected = np.ascontiguousarray(master[first:], dtype='<f4') * 2**-23
    np.testing.assert_array_equal(np.frombuffer(result, '<u4').reshape(expected.shape), expected.view('<u4'))
    return expected.size


def xll(residual, rate):
    # Tables 8-1 and 8-4. Direct L/R, both residual, no interchannel
    # decorrelation. Two linear-coded segments in channel-major order.
    code, _ = RATE_FIELDS[rate]
    header = bits((10, 11), (4, 1), (2, 0), (5, 23), (5, 23), (4, code),
                  (4, 0), (4, 0b1011), (11, 6), (13, 0))
    words = np.where(residual < 0, -2 * residual - 1, 2 * residual)
    assert np.max(words) < 2**24
    segments = [byte_pack(prefix + ''.join(f'{v:024b}' for v in group.T.flat))
                for prefix, group in zip((bits((2, 2), (5, 0), (5, 23)), '1'), np.split(words, 2))]
    navi = protected(''.join(bits((16, len(group) - 1)) for group in segments))
    body = protected(header.ljust(80, '0')) + navi + b''.join(segments)
    body += bytes(-(14 + len(body)) % 4)
    common = bits((32, 0x41a29547), (4, 0), (8, 13), (5, 15), (16, 13 + len(body)), (8, 1),
                  (4, len(residual).bit_length() - 2), (5, 15), (3, 0), (5, 10))
    frame = protected(common.ljust(96, '0'), 4) + body
    return packet([b''], kind=14, rate=rate, extra=frame)


def ma(args, ff, cores, coded, master, rate, factor):
    stock, before, _, _ = pair_planes(args.pairs, cores, '--double-rate' if factor == 2 else None)
    target = np.repeat(master, factor, axis=0)
    if factor == 2:
        target[1::2] = (target[1::2] + np.roll(master, -1, axis=0)) // 2
    residual = (target - stock).reshape(len(cores), -1, 2)
    assert np.all(np.count_nonzero(residual, axis=1) > 0)
    packets = [core + xll(r, rate * factor) for core, r in zip(cores, residual)]
    data = b''.join(packets)
    with tempfile.TemporaryDirectory() as work:
        output = Path(work) / 'ma.wav'
        subprocess.run([args.dcadec, '-q', '-b', '-', output], input=data, check=True)
        with FloatWave(output) as wave:
            assert (wave.sample_rate, wave.channels, wave.frames) == (rate * factor, 2, len(target))
            result = np.frombuffer(wave.read(wave.frames), '<f4').reshape(-1, 2)
            np.testing.assert_array_equal(result * 2**23, target)
    # FFmpeg 9.1 adds the same residuals to the untransformed coded
    # channels. The parallel AMODE 2 encode provides those values.
    ref = np.frombuffer(decode_pair(ff, data), '<f4').reshape(-1, 2) * 2**23
    np.testing.assert_array_equal(ref, target + coded - stock)
    speakers = ['FL', 'FR']
    samples = native(args.tool, 'dts-xll-core', packets, rate * factor, speakers, target)

    # Split every XLL header across two AUs. At the Core clock the first
    # AU is heard in speaker order. At twice the rate it is preroll only.
    delayed = [core + packet([b''], kind=14, rate=rate * factor, extra=data, delay=1, offset=offset)
               for core, data, offset in layers(packets, buffered=True)]
    if factor == 1:
        audible = np.vstack((before[:512], target[512:]))
        buffered = native(args.tool, 'dts-xll-core', delayed, rate, speakers, audible, fallback=1)
    else:
        buffered = native(args.tool, 'dts-xll-core', delayed, 2 * rate, speakers, target, start=1)
    return dict(profile='MA', samples=samples, buffered=buffered, ffmpeg_diff=int(np.count_nonzero(ref != target)),
                order_diff=int(np.count_nonzero(stock != before)))


def hra_packet(core, au, rate, split):
    # libdcaenc uses one subframe of two eight-sample groups. Give both
    # rears distinct low-band pulses and each of the four feeds a predicted
    # high band. X96 has one set, regardless of the two low-band layouts.
    rears = (3, 2) if split and au % 2 else (2, 3)
    sets = [(ch,) for ch in rears] if split else [rears]
    parts = []
    for group in sets:
        n = len(group)
        mask = sum(2 << (ch - 2) for ch in group)
        head = bits((3, n - 1), (5, mask), (1, 0)) + coding(n)
        side = '00' * n + '00010' * (2 * n) + '00' * n + '101110' * (2 * n)
        low = ''.join(block(pulse(ch, step, band)) for step in (2 * au, 2 * au + 1)
                      for ch in group for band in (0, 1))
        parts.append(set_header(head) + byte_pack(side + low + '1' * 16))
    frame = bits((32, 0x47004a03), (6, 12 if split else 10), (1, 1), (5, 10), (2, len(sets) - 1))
    sizes = ''.join(bits((14, len(p) - 1)) for p in parts)
    rear = protected(frame + sizes + bits((11, 6)), 4) + b''.join(parts)
    rear += bytes(-len(rear) % 4)

    head = '0' + '100000' * 4 + '000' * 4 + '101' * 4 + '111' * 4 + '1' * 48
    side = '1' * 4 + '0' * 48 + '011' * 4 + '101110' * 4  # PMODE, PVQ 0, ABITS96 3, scale 46
    high = ''.join(block(pulse(ch, step, 32)) for step in (2 * au, 2 * au + 1) for ch in (0, 1, *rears))
    part = set_header(head) + byte_pack(side + high + '1' * 16)
    frame = bits((32, 0x1d95f262), (6, 9), (4, 8), (1, 1), (2, 0), (12, len(part) - 1), (3, 3))
    high = protected(frame, 4) + part
    high += bytes(-len(high) % 4)
    code, clock = RATE_FIELDS[rate * 2]
    descriptor = bits((3, 0), (5, 23), (4, code), (8, 3), (1, 1), (1, 0), (1, 1), (2, 2), (12, 0x42),
                      (7, 0), (12, 0xc1), (14, len(rear) - 1), (12, len(high) - 1))
    return core + multiplex([(descriptor, rear + high)], order=[0], masks=[1], links=[0], clock=clock)


def hra(args, ff, cores, rate):
    paired = [hra_packet(c, i, rate, False) for i, c in enumerate(cores)]
    split = [hra_packet(c, i, rate, True) for i, c in enumerate(cores)]
    stock, before, _, _ = pair_planes(args.pairs, paired, '--hra')
    ref = np.frombuffer(decode_pair(ff, b''.join(paired)), '<f4').reshape(-1, 4) * 2**23
    np.testing.assert_array_equal(ref[:, :2], stock)
    np.testing.assert_array_equal(ref[:, 2:], before[:, 2:])
    assert np.any(before[:, 2] != before[:, 3])
    speakers = ['FL', 'FR', 'Lsr', 'Rsr']
    samples = native(args.tool, 'dts-hra', paired, 2 * rate, speakers, before)
    divided = native(args.tool, 'dts-hra', split, 2 * rate, speakers, before)
    suffix = native(args.tool, 'dts-hra', split, 2 * rate, speakers, before, start=3)
    return dict(profile='HRA', samples=samples, split=divided, suffix=suffix,
                ffmpeg_diff=int(np.count_nonzero(ref != before)))


def verify(args):
    lib = load_dcaenc(args.libdcaenc)
    ff = [args.ffmpeg, '-nostdin', '-v', 'error', '-xerror']
    lr = np.array(stereo_noise(8 * 512, 1409), dtype=np.int32).reshape(-1, 2)
    ms = np.column_stack((lr[:, 0] + lr[:, 1], lr[:, 0] - lr[:, 1])) // 2
    # The encoder emits 512 frames of delay. Feeding one additional zero
    # block keeps the last AU a normal Core frame suitable for ExSS.
    master = np.pad(lr >> 8, ((512, 0), (0, 0)))
    for rate in (32000, 44100, 48000):
        for flags in (2, 10):
            matrix, direct = (encode_dcaenc(lib, rate, flags, mode, 24 * rate, ms.ravel().tolist(), flush=False)
                              for mode in (3, 2))
            for a, b in zip(matrix, direct):
                assert a[:8] == b[:8] and a[8] ^ b[8] == 0x40 and a[9:] == b[9:]
            varied = [a if i % 4 in (0, 3) else b for i, (a, b) in enumerate(zip(matrix, direct))]
            schedules = (('AMODE2', direct), ('AMODE3', matrix), ('switch', varied))
            for factor in ((1, 2) if rate == 48000 else (1,)):
                coded, _, _, _ = pair_planes(args.pairs, direct, '--double-rate' if factor == 2 else None)
                for label, cores in schedules:
                    result = ma(args, ff, cores, coded, master, rate, factor)
                    print(json.dumps(dict(rate=rate * factor, filts=flags >> 3, coding=label, **result)))
            if rate >= 44100:
                for label, cores in schedules:
                    result = hra(args, ff, cores, rate)
                    print(json.dumps(dict(rate=2 * rate, filts=flags >> 3, coding=label, **result)))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tool', type=Path)
    parser.add_argument('libdcaenc', type=Path)
    parser.add_argument('pairs', type=Path)
    parser.add_argument('dcadec', type=Path)
    parser.add_argument('--ffmpeg', default='ffmpeg')
    verify(parser.parse_args())
