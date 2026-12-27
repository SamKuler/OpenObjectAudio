# SPDX-License-Identifier: Apache-2.0
"""Measure authored JOC rows against external E-AC-3 PCM without a QMF reference.

PYTHONPATH=python python3 -B tests/joc_phase_reference.py build/libooa.dylib --ffmpeg ffmpeg
"""
import argparse
import json
from pathlib import Path
import subprocess

import numpy as np
import ooa

from cli_tests import eac3_crc, programme_groups, put_bits


AU = 1536
SECTION = 12 * AU
# Encoded x, y and expected linear gain for each section.
GAINS = ((4, 0, 1.), (5, 6, 2.375), (3, 12, .6875), (4, 0, 1.))
SAMPLES = SECTION * len(GAINS)
FREQUENCIES = ((997, 7327, 12113), (1237, 6151, 10903))
ROW_GAIN = 3 * 820 / 4096  # coarse +3
# Whole-block harmonic numbers. Repeating a long MDCT bin 2*k-1
# places the dominant line at k cycles per 256 output samples.
SURROUND = ((9, 18, 30), (12, 21, 33))
HEIGHTS = ((15,), (25,))


def signal(rate):
    t = np.arange(SAMPLES - 256) * (2 * np.pi / rate)  # FFmpeg adds 256 samples
    front = [.18 * np.sin(f * t) for f in (365, 421, 597)]
    sides = [sum(a * np.sin(f * t) for a, f in zip((.175, .30, .19), row)) for row in FREQUENCIES]
    return np.column_stack(front + sides).astype("<f4").tobytes()


def attach(frame, template, index, config, columns=(3, 4)):
    # c_api_room's 43-byte EMDF contains two active bed feeds and a nine-byte
    # JOC payload starting at bit 245. Keep both one-band row descriptors.
    aux = bytearray(template[-47:-4])
    joc = 245
    x, y, _ = GAINS[index * AU // SECTION]
    put_bits(aux, joc, 3, config)
    put_bits(aux, joc + 12, 3, x)
    put_bits(aux, joc + 15, 5, y)
    put_bits(aux, joc + 20, 10, index + 1)
    matrix = joc + 30 + 2 * 8
    put_bits(aux, matrix, 26, 0)
    for column in columns:  # one bit per zero, seven for +3
        put_bits(aux, matrix + column, 7, 0b1010100)
        matrix += 13 if config == 4 else 11
    result = bytearray(frame[:-2] + b"\0" + aux + template[-4:])
    if len(result) > 4096:
        raise ValueError("E-AC-3 syncframe exceeds frmsiz")
    put_bits(result, 21, 11, len(result) // 2 - 1)
    result[-2:] = eac3_crc(result).to_bytes(2, "big")
    return result


def decode(library, data, rate, intent, timing, base_channels=5):
    with library.decoder(intent=intent) as decoder:
        info, *blocks = decoder.decode([data])
    delay, tail = timing
    assert (info.sample_rate, info.delay_samples, info.tail_samples) == (rate, delay, tail)
    clock = -delay
    for block in blocks:
        assert block.start_sample == clock
        clock += block.sample_count
    assert clock == SAMPLES + tail - delay
    pcm = np.concatenate([np.asarray(block.planes) for block in blocks], axis=1)
    if intent == "base":
        roles = ("front_left", "front_right", "centre", "surround_left", "surround_right",
                 "top_front_left", "top_front_right")
        assert tuple(s.name for s in info.speakers) == roles[:base_channels]
    assert pcm.shape == (2 if intent == "scene" else base_channels, SAMPLES + tail)
    return pcm[:, delay:delay + SAMPLES]


def measure(inputs, rows, rate, shifted, probes=FREQUENCIES):
    # A whole-record Hilbert transform is an independent ideal quadrature
    # reference above the transition band. The direct control uses no FFT.
    envelope = np.repeat([gain for _, _, gain in GAINS], SECTION)
    edges = range(SECTION, SAMPLES, SECTION)
    for i in edges:
        envelope[i:i + 256] = np.linspace(envelope[i - 1], envelope[i], 256, endpoint=False)
    target = inputs * envelope * ROW_GAIN
    if shifted:
        target = np.fft.irfft(-1j * np.fft.rfft(target))

    def worst_snr(begin, end):
        expected = target[:, begin:end]
        error = expected - rows[:, begin:end]
        return float(np.min(10 * np.log10(np.sum(expected**2, axis=1) / np.sum(error**2, axis=1))))

    # Synchronous detection on the middle eight AUs of each plateau. Check
    # complex gain directly against the selected input, with no lag or level fit.
    normalized = []
    t = np.arange(SECTION - 4 * AU) * (-2j * np.pi / rate)
    window = np.hanning(len(t))
    for index, (_, _, gain) in enumerate(GAINS):
        begin = index * SECTION + 2 * AU
        region = slice(begin, begin + len(t))
        for side, frequencies in enumerate(probes):
            for f in frequencies:
                probe = window * np.exp(f * t)
                carrier = inputs[side, region] @ probe
                assert 2 * abs(carrier) / window.sum() > .1, (rate, f)
                transfer = (rows[side, region] @ probe) / carrier
                normalized.append(transfer / (gain * ROW_GAIN * (-1j if shifted else 1)))

    return dict(interior_db=worst_snr(4096, -4096),
                transition_db=min(worst_snr(i - 512, i + 768) for i in edges),
                max_phase_error_deg=float(np.max(np.abs(np.angle(normalized, deg=True)))),
                max_gain_error=float(np.max(np.abs(np.abs(normalized) - 1))))


def spectral_frame(rate, acmod, pilots, channel_map=None, *, substream=0, terminal=True, lfe=False,
                   aux=b"", complexity=None):
    """A/52:2018 Tables E1.2–E1.4. Six uncoupled blocks, 73 full-precision bins."""
    dependent = channel_map is not None
    count = len(pilots)
    frame = bytearray(128 + 6 * (count * 73 + 7 * lfe) * 2 + 2 * ((len(aux) + 1) // 2))
    pos = 0

    def put(width, value):
        nonlocal pos
        put_bits(frame, pos, width, value)
        pos += width

    put(16, 0x0b77)
    put(2, int(dependent))
    put(3, substream)
    put(11, len(frame) // 2 - 1)
    if rate < 32000:
        put(2, 3)
        put(2, (24000, 22050, 16000).index(rate))  # fscod2, six blocks implicit
    else:
        put(2, (48000, 44100, 32000).index(rate))
        put(2, 3)
    put(3, acmod)
    put(1, int(lfe))
    put(5, 16)
    put(5, 31)
    put(1, int(dependent and terminal))
    if dependent:
        if terminal:
            put(8, 0)  # final dependent, unity compr
        put(1, 1)
        put(16, channel_map)
    put(2, 0)  # no mixing or information metadata
    put(1, int(complexity is not None))
    if complexity is not None:
        put(6, 1)
        put(8, 1)  # extension type A
        put(8, complexity)
    put(2, 2)   # per-block exponent strategies, no AHT
    put(10, 0)  # frame SNR, long blocks, no optional tools
    if acmod > 1:
        put(6, 0)   # coupling off, then reuse that setting
    for _ in pilots:
        put(2, 3)  # D45
    put(10 * count, 0)  # reuse through block 5
    if lfe:
        put(6, 32)  # D15, then reuse
    if not dependent:
        put(5 * count, 0)  # converter exponent strategies
    put(10, 1023)  # maximum SNR with exponent 0 selects 16-bit mantissas
    put(1, 0)
    for block in range(6):
        put(2, 0)  # dynrng and SPX
        if acmod == 2:
            put(1 if block else 4, 0)  # stereo rematrixing
        if not block:
            put(6 * count, 0)  # chbwcod = 0
            for _ in pilots:
                put(4, 0)
                for _ in range(6):
                    put(7, 62)  # three zero exponent deltas
                put(2, 0)
            if lfe:
                put(4, 0)
                put(7, 62)
                put(7, 62)
        if not dependent:
            put(1, 0)  # convsnroffste
        for row in pilots:
            for harmonic in row:
                put_bits(frame, pos + 16 * (2 * harmonic - 1), 16, 3072)
            pos += 73 * 16
        if lfe:
            put(16, 1536)
            put(6 * 16, 0)
    if aux:
        assert pos <= (len(frame) - 4 - len(aux)) * 8
        frame[-4-len(aux):-4] = aux
        frame[-4:-2] = ((len(aux) << 5) | 2).to_bytes(2, "big")
    frame[-2:] = eac3_crc(frame).to_bytes(2, "big")
    return frame


def spectral_stream(rate, config, columns, template):
    main = spectral_frame(rate, 3, ((4,), (5,), (6,)))  # L, C, R
    if config == 4:
        extra = spectral_frame(rate, 6, SURROUND + HEIGHTS, 0x1810)
    else:
        extra = spectral_frame(rate, 2, SURROUND, 0x1800)
    return b"".join(main + attach(extra, template, i, config, columns) for i in range(SAMPLES // AU))


def verify(library, data, rate, config, pcm, columns=(3, 4), probes=FREQUENCIES):
    native = decode(library, data, rate, "base", (0, 0), len(pcm))
    timing = (1217, 2432) if config >= 3 else (577, 1152)
    rows = decode(library, data, rate, "scene", timing)
    shifted = config >= 3 and columns == (3, 4)
    result = measure(pcm[list(columns)], rows, rate, shifted, probes)
    result.update(rate=rate, config=config, base_peak_error=float(np.max(np.abs(pcm - native))))
    assert result["base_peak_error"] < 1e-6, result
    assert min(result["interior_db"], result["transition_db"]) > 70, result
    assert result["max_phase_error_deg"] < .01 and result["max_gain_error"] < .001, result
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("library", type=Path)
    parser.add_argument("--ffmpeg", default="ffmpeg")
    args = parser.parse_args()
    library = ooa.Library(args.library)
    template = Path(__file__).with_name("c_api_room.ec3").read_bytes()

    def run(payload, *options):
        return subprocess.check_output([args.ffmpeg, "-nostdin", "-v", "error", "-xerror", "-cpuflags", "0",
                                        *map(str, options), "pipe:1"], input=payload)

    def reference(payload, consistent):
        return run(payload, "-f", "eac3", "-cons_noisegen", consistent, "-drc_scale", 0, "-err_detect", "explode",
                   "-i", "pipe:0", "-f", "f32le")

    for rate in (32000, 44100):
        base = run(signal(rate), "-f", "f32le", "-ar", rate, "-channel_layout", "5.0(side)", "-i", "pipe:0",
                   "-c:a", "eac3", "-b:a", "640k", "-channel_coupling", 0, "-f", "eac3")
        groups = programme_groups(base)
        assert len(groups) * AU == SAMPLES
        original = reference(base, 0)
        for config in (0, 3):
            data = b"".join(attach(frame, template, i, config) for i, (frame,) in enumerate(groups))
            # Disable frame-derived noise seeds only for the payload-invariance
            # check. Compare both decoders with their actual per-frame seeds.
            assert reference(data, 0) == original
            pcm = np.frombuffer(reference(data, 1), dtype="<f4").reshape(-1, 5).T
            print(json.dumps(verify(library, data, rate, config, pcm), allow_nan=False))

    # FFmpeg 9.1 decodes the full-rate twin. Only the clock and CRCs
    # differ, with identical mantissas and no zero-bit dither.
    for rate in (16000, 22050, 24000):
        for config, columns in ((0, (3, 4)), (3, (3, 4)), (4, (3, 4)), (4, (5, 6))):
            data = spectral_stream(rate, config, columns, template)
            twin = spectral_stream(2 * rate, config, columns, template)
            channels = 7 if config == 4 else 5
            pcm = np.frombuffer(reference(twin, 1), dtype="<f4").reshape(-1, channels).T
            pilots = SURROUND if columns == (3, 4) else HEIGHTS
            probes = np.array(pilots) * rate / 256
            result = verify(library, data, rate, config, pcm, columns, probes)
            result.update(columns=columns, reference_rate=2 * rate)
            print(json.dumps(result, allow_nan=False))


if __name__ == "__main__":
    main()
