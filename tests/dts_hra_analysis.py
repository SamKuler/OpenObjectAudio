# SPDX-License-Identifier: Apache-2.0
"""Check HRA against encoder analysis, the original stereo master and named LFE outputs.

The Core is libdcaenc v3 output. This offline test authors XBR from actual
quantization errors and carries a second independently encoded feed in XXCH.
See docs/formats/dts-independent.md for build instructions.
"""
import argparse
import ctypes as ct
import hashlib
import json
import math
from pathlib import Path
import subprocess
import tempfile

import numpy as np

from dts_core_layouts import read
from dts_core_reference import encode_dcaenc, load_dcaenc, stereo_noise
from dts_xxch_reference_extensions import byte_pack, protected, set_header, xxch_frame
from extract_dts_tables import PDF_SHA256, indexed_rows
from extract_etsi_tables import checked
from fixtures.dts_embedded import bits, CLOCKS, multiplex, RATE_FIELDS
import ooa
from streams_oracle import worker
from verify_audio import FloatWave


def tables(pdf):
    data = checked(pdf.read_bytes(), PDF_SHA256, pdf)
    text = subprocess.check_output(['pdftotext', '-layout', '-enc', 'UTF-8', '-', '-'], input=data).decode()
    annex = text.rpartition('Annex D (normative):')[-1].replace(',', '.')

    def levels(clause, size, valid):
        return np.array([int(r[0]) for r in indexed_rows(annex, clause, 3, size)[:valid]])

    fir = np.array(indexed_rows(annex, 'D.8', 5, 512), dtype=float)
    return levels('D.1.2', 128, 125), levels('D.2.1', 32, 27), levels('D.2.2', 32, 27), fir


def dequantize(symbols, gain):
    # Table 6-16. Keep 23 significant bits in each subband's Q22 gain.
    drop = np.maximum(0, np.frexp(gain)[1] - 23)
    step = ((gain >> drop) << drop)[..., None]
    return np.clip((symbols * step + (1 << 21)) >> 22, -8388608, 8388607)


def stereo(bands):
    return np.stack((bands[:, 0] + bands[:, 1], bands[:, 0] - bands[:, 1]), axis=1)


def synthesize(bands, taps):
    # C.3.6 in binary64. Use a dense cosine transform followed by
    # convolution over the 16 blocks of the 512-tap prototype.
    positions = np.arange(32) + .5
    transform = .25 * np.cos(np.outer(positions, positions) * math.pi / 32)
    x = bands.transpose(0, 3, 1, 2).reshape(-1, 2, 32) @ transform
    y = np.zeros_like(x)
    for age, coeff in enumerate(taps.reshape(16, 32)):
        source = x[:len(x) - age]
        y[age:] += ((-source if age % 2 else source) - source[..., ::-1]) * coeff
    return y.transpose(0, 2, 1).reshape(-1, 2) * (128 * math.sqrt(2))


def residual(errors, scales, step):
    # Tables 6-14..16. One set, all 32 bands. ABITSH=13 packs ten signed
    # bits per correction. Select the smallest scale that fits the whole AU.
    levels = scales * step / 2**22
    indices = np.searchsorted(levels * 511, np.max(np.abs(errors), axis=-1))
    symbols = np.rint(errors / levels[indices][..., None]).astype(np.int64)
    layers = []
    for scale, codes in zip(indices, symbols):
        side = '10' * 2 + '1101' * 64 + '111' * 2 + ''.join(f'{s:07b}' for s in scale.flat)
        groups = codes.reshape(2, 32, 2, 8).transpose(2, 0, 1, 3)
        payload = byte_pack(side + ''.join(f'{v & 1023:010b}' for v in groups.flat) + '1' * 16)
        header = bits((32, 0x655e315e), (6, 11), (2, 0), (14, len(payload) - 1),
                      (1, 0), (3, 1), (2, 0), (5, 31), (5, 31))
        layer = protected(header.ljust(80, '0'), 4) + payload
        layers.append(layer + bytes(-len(layer) % 4))
    return layers, dequantize(symbols, scales[indices] * step)


def packet(core, xbr, mono, rate):
    # Reuse libdcaenc's mono coding fields and audio. The five SSC/PSC
    # bits after its 45-bit channel header come from the primary Core.
    text = bits((8 * len(mono), int.from_bytes(mono, 'big')))
    head = bits((3, 0), (11, 0x400), (1, 0)) + text[111:156]
    group = set_header(head) + byte_pack(text[161:])
    xxch = xxch_frame([group], 17, 0x26)
    xxch += bytes(-len(xxch) % 4)
    code, clock = RATE_FIELDS[rate]
    desc = bits((3, 0), (5, 23), (4, code), (8, 3), (3, 5), (2, 3), (16, 0x100a),
                (7, 0), (12, 0x61), (14, len(xbr) - 1), (14, len(xxch) - 1))
    return core + multiplex([(desc, xbr + xxch)], order=[0], masks=[1], links=[0],
                            clock=clock, ticks=512 * CLOCKS[clock] // rate)


def named_pcm(decoder, stream, roles, rate, length):
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        subprocess.run([decoder, '-q', '-b', '-m', '-', root / 'ref_%s.wav'], input=stream, check=True)
        result = []
        for role in roles:
            with FloatWave(root / f'ref_{role}.wav') as wav:
                assert (wav.channels, wav.sample_rate, wav.frames) == (1, rate, length)
                result.append(np.frombuffer(wav.read(length), '<f4'))
        return np.column_stack(result)


def snr(reference, decoded):
    return 10 * np.log10(np.sum(reference**2, axis=0) / np.sum((reference - decoded)**2, axis=0))


def verify(args, library, encoder, annex, rate, filts, factor, mode):
    master = np.array(stereo_noise(12 * 512, 225), np.int32).reshape(-1, 2)
    matrix = mode == 3
    pair = master
    if matrix:
        left, right = master.T
        pair = np.column_stack((left + right, left - right)) // 2
    t = np.arange(len(pair)) / rate
    first = (.12 * 2**31 * np.sin(2 * math.pi * 43 * t)).astype(np.int32)
    second = (.15 * 2**31 * np.sin(2 * math.pi * 89 * t) * np.sin(math.pi * t / t[-1])**2).astype(np.int32)
    flags = 2 + 8 * filts
    rows = []

    def observe(handle):
        row = np.empty((2, 32, 34), dtype=np.int32)
        encoder.read_stereo_analysis(handle, row.ctypes.data)
        rows.append(row)

    samples = np.column_stack((pair, first)).ravel().tolist()
    primary = encode_dcaenc(encoder, rate, flags | 4, mode, rate * factor, samples, flush=False, observe=observe)
    mono = encode_dcaenc(encoder, rate, flags, 0, rate * 12, second.tolist(), flush=False)
    scales, lossy, lossless, fir = annex
    rows = np.stack(rows)
    gain = scales[rows[..., 1]] * lossy[rows[..., 0]]
    base = dequantize(rows[..., 2:18], gain)
    # libdcaenc's analysis samples have seven extra fractional bits.
    analysis = rows[..., 18:] / 128
    layers, add = residual(analysis - base, scales, lossless[13])
    assert np.all(np.any(add, axis=(2, 3)))
    packets = [packet(c, x, m, rate) for c, x, m in zip(primary, layers, mono)]
    stream = b''.join(packets)
    frames = 512 * len(primary)
    roles = ['FL', 'FR', 'LFE', 'LFE2']
    raw, info = worker(args.tool, 'dts-hra', stream, 'decode')
    assert (info['speakers'], info['frames'], info['sample_rate'], info['fallback_units']) == (roles, frames, rate, 0)
    actual = np.frombuffer(raw, '<f4').reshape(-1, 4)
    stock = named_pcm(args.dcadec, stream, ('L', 'R', 'LFE', 'LFE2'), rate, frames)
    np.testing.assert_array_equal(actual[:, 2:], stock[:, 2:])
    np.testing.assert_array_equal(stock[:, 3:], named_pcm(args.dcadec, b''.join(mono), ['C'], rate, frames))
    assert np.any(stock[:, 2] != stock[:, 3]) and np.all(np.any(stock, axis=0))
    if not matrix:
        np.testing.assert_array_equal(actual, stock)
    suffix = read(library, packets, rate, 'native_hra_v1', roles, actual, 7)
    lfe2_db = snr(second / 256, actual[512:, 3].astype(float) * 2**23)
    assert lfe2_db > 60

    core, _ = worker(args.tool, 'dts-core', b''.join(primary), 'decode')
    plain = np.frombuffer(core, '<f4').reshape(-1, 3)[:, :2].astype(float) * 2**23
    restored = actual[:, :2].astype(float) * 2**23
    taps = fir[:, 1 - filts]
    before = synthesize(stereo(base) if matrix else base, taps)
    after = synthesize(stereo(base + add) if matrix else base + add, taps)
    core_snr, hra_snr = snr(master / 256, plain[512:]), snr(master / 256, restored[512:])
    ref_snr = np.stack((snr(before, plain), snr(after, restored)))
    assert np.min(ref_snr) > 95 and np.min(hra_snr) > 65 and np.all(hra_snr > core_snr)
    # The analysis/synthesis filter pair also colours the source. Measure
    # quantization improvement against the same *unquantized* filter output.
    target = synthesize(stereo(analysis) if matrix else analysis, taps)
    gain_db = snr(target, restored) - snr(target, plain)
    assert np.min(gain_db) > 20
    reverse = {}
    if matrix:
        # Adding the coded residual after the stereo matrix gives a control for order.
        wrong = synthesize(stereo(base) + add, taps)
        separation = snr(target, restored) - snr(target, wrong)
        assert np.min(separation) > 20
        # dcadec 0.2.0 skips the front matrix when XXCH is present.
        coded = synthesize(base + add, taps)
        stock_db = snr(coded, stock[:, :2].astype(float) * 2**23)
        reverse = dict(swapped_db=snr(master / 256, wrong[512:]).tolist(), separation_db=separation.tolist(),
                       dcadec_coded_db=stock_db.tolist(), dcadec_diff=int(np.count_nonzero(stock != actual)))
    return dict(rate=rate, filts=filts, mode=mode, bitrate=rate * factor, aus=len(primary),
                sha256=hashlib.sha256(stream).hexdigest(), direct_db=ref_snr.tolist(), lfe2_db=lfe2_db,
                clone_samples=suffix, core_db=core_snr.tolist(), hra_db=hra_snr.tolist(),
                quantization_gain_db=gain_db.tolist(),
                peak_q23=float(max(np.max(np.abs(before - plain)), np.max(np.abs(after - restored)))), **reverse)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tool', type=Path)
    parser.add_argument('library', type=Path)
    parser.add_argument('encoder', type=Path, help='libdcaenc v3 built with fixtures/dts_core_analysis.c')
    parser.add_argument('dcadec', type=Path)
    parser.add_argument('pdf', type=Path)
    args = parser.parse_args()
    lib = load_dcaenc(args.encoder)
    lib.read_stereo_analysis.argtypes = [ct.c_void_p, ct.c_void_p]
    lib.read_stereo_analysis.restype = None
    inputs = (args, ooa.Library(args.library), lib, tables(args.pdf))
    for clock in (48000, 44100, 32000, 24000, 22050, 16000, 12000, 8000):
        for flag in (0, 1):
            for multiplier in (8, 14, 24):
                for amode in (2, 3):
                    print(json.dumps(verify(*inputs, clock, flag, multiplier, amode)), flush=True)
