# SPDX-License-Identifier: Apache-2.0
"""E-AC-3 programme 1 to controlled ISF speakers, using independent transform equations.

PYTHONPATH=python:. python3 -B tests/joc_isf_reference.py build/libooa.dylib tables.json ooa_etsi_isf_tables.hpp
"""
import argparse
import json
from itertools import product
from pathlib import Path
from tempfile import TemporaryDirectory

import numpy as np
import ooa

from joc_phase_reference import AU, GAINS, spectral_frame
from tools.design_joc_phase import design
import truehd_render_isf as isf  # Shared OAMD writer and numerical room model only.


RATES = (48000, 22050, 32000, 16000, 44100, 24000)
PILOTS = (4, 6, 9, 1, 17, 24, 31)  # L R C Ls Rs and either rear or upper pair.
SAMPLES = 3 * AU
EVENTS = ((0, 2048), (AU + 355, 2002), (2 * AU + 31, 512))
FORMATS = ("3100", "5300", "7300", "9500", "7530")  # TS 103 420 Table 11b, up to 15 rows plus LFE.
PROFILES = {3: "ooa-isf-reference-v1", 4: "ooa-isf-916-approx-v1", 5: "ooa-isf-overlap-v1",
            6: "ooa-polar-v1"}
TARGETS = {3: tuple(isf.MODES), 4: ("9.1.6",), 5: ("5.1.6", "7.1.6", "9.1", "9.1.2", "9.1.4", "9.1.6"),
           6: ("5.1.2-top-front",)}


def pack(bits):
    bits += "0" * (-len(bits) % 8)
    return int(bits, 2).to_bytes(len(bits) // 8, "big")


def columns(config):
    return 5 if config in (0, 3) else 7


def row_count(fmt):
    return sum(map(int, FORMATS[fmt]))


def levels(index, fmt):
    return [None if index == 1 and i == 2 else (0, 3, -6)[(i + index) % 3]
            for i in range(row_count(fmt) + 1)]


def selection(index, config, fmt):
    # Rotate the JOC columns on every AU. Upper and middle rows share
    # some essence but carry separate gains and layer balances.
    return (np.arange(row_count(fmt)) + 2 * index) % columns(config)


def emdf(index, config, fmt, sequence):
    # TS 103 420 Tables 22–25. One LFE followed by ISF in MULZ order.
    # The second update is 17 EMDF samples + 18 OAMD samples + 10 * 32.
    offset = ("00", "0110", "1011111")[index]
    ramp = ("1111111", "1111110", "01")[index]
    timing = offset + "000" + ("001010" if index == 1 else "000000") + ramp + "1"
    states = {0: "00010", 3: "01000110010", -6: "01001010010", None: "10"}
    count = row_count(fmt)
    native = isf.objects(f"{count:05b}00011001{fmt:03b}", "".join(states[db] for db in levels(index, fmt)),
                         timing=timing, trim=isf.ANGULAR[index].bits(count + 1))
    x, y, _ = GAINS[index]
    joc = f"{config:03b}{count - 1:06b}000{x:03b}{y:05b}{sequence:010b}" + "10000000" * count
    for selected in selection(index, config, fmt):
        joc += "".join("1010100" if i == selected else "0" for i in range(columns(config)))

    # TS 103 420 Table 56. Explicit group 2 and codec data, discard off.
    def payload(kind, data, shift):
        onset = f"1{shift:011b}0" if shift else "0"
        settings = onset + "01100" + "100000000" + "0" + ("" if shift else "100") + "0000000"
        return f"{kind:05b}" + settings + f"{len(data):08b}0" + "".join(f"{v:08b}" for v in data)

    body = pack("00000" + payload(11, native, 17 if index == 1 else 0)
                + payload(14, pack(joc), 0) + "00000010000000000")
    return b"\x58\x38" + len(body).to_bytes(2, "big") + body


def stream(rate, config, fmt, first_au):
    # TS 102 366 Table E.1.4. I0 and its dependent are outside the selected
    # programme. D0 replaces I1's L and adds both surrounds. The JOC
    # owner D1 replaces R or adds the extra pair, and supplies the LFE.
    # I0's own complete JOC/OAMD pair requests a splice at every AU.
    skip = spectral_frame(rate, 2, ((2,), (3,)))
    skip += spectral_frame(rate, 3, ((7,), (8,), (11,)), 0x5801, lfe=True, aux=emdf(0, 0, 0, 0), complexity=5)
    right = 5 if columns(config) == 5 else 6
    main = spectral_frame(rate, 3, ((10,), (9,), (right,)), substream=1)
    first = spectral_frame(rate, 3, ((4,), (1,), (17,)), 0x9800, terminal=False)
    if columns(config) == 5:
        pair = 1, ((6,),), 0x2001
    else:
        pair = 2, ((24,), (31,)), 0x0201 if config == 1 else 0x0011
    prefix = skip + main + first
    groups = []
    for i in range(3):
        # Wrap 1023 to 1 in the first segment. Keep counting across rate changes.
        sequence = (1021 + first_au + i) % 1023 + 1
        aux = emdf(i, config, fmt, sequence)
        last = spectral_frame(rate, *pair, substream=1, lfe=True, aux=aux, complexity=row_count(fmt) + 1)
        groups.append(prefix + last)
    return groups, len(skip), len(prefix)


def source(config):
    # TS 102 366 6.9.4, direct cosine sum and alpha-5 KBD overlap-add.
    frequencies = [2 * k - 1 for k in PILOTS[:columns(config)]] + [0]
    magnitude = np.array([3072] * columns(config) + [1536]) / 16384
    angle = np.pi / 512 * np.outer(np.arange(512) + 128.5, 2 * np.array(frequencies) + 1)
    kaiser = np.kaiser(257, 5 * np.pi).cumsum()
    window = np.sqrt(kaiser[:-1] / kaiser[-1])
    block = -np.cos(angle) * magnitude * np.r_[window, window[::-1]][:, None]
    pcm = np.tile(block[:256] + block[256:], (SAMPLES // 256, 1))
    pcm[:256] = block[:256]
    return pcm.astype(np.float32)


def reconstruct(pcm, config, fmt, window, taps):
    # TS 103 420 6.6.4–6, 7.2–3. Shape is slot, channel, band.
    gains = np.repeat([g for _, _, g in GAINS[:3]], AU)
    for start in (AU, 2 * AU):
        gains[start:start+256] = np.linspace(gains[start-1], gains[start], 256, endpoint=False)
    restored = pcm * gains[:, None]
    shifted = config >= 3
    delay, tail = (1217, 2432) if shifted else (577, 1152)
    slots = (SAMPLES + tail) // 64
    history = np.pad(restored[:, :-1], ((576, tail), (0, 0)))
    chunks = np.lib.stride_tricks.sliding_window_view(history, 640, axis=0)[::64, :, ::-1]
    folded = (chunks * window).reshape(slots, columns(config), 5, 128).sum(axis=2)
    j, k = np.arange(128), np.arange(64) + .5
    bands = folded @ np.exp(1j * np.pi / 64 * np.outer(j - .5, k))
    if shifted:
        low = bands[:, 3:5, 0].copy()
        bands = np.pad(bands[:-10], ((10, 0), (0, 0), (0, 0)))
        bands[:, 3:5] *= -1j
        for side in (0, 1):
            bands[:, side + 3, 0] = np.convolve(low[:, side], taps[np.abs(np.arange(-10, 11))])[:slots]

    # Interpolate the one-band matrices in physical QMF slots. The tail
    # holds the final transmitted matrix, including the low-band FIR.
    weights = np.zeros((slots, row_count(fmt), columns(config)))
    previous = np.zeros_like(weights[0])
    fraction = np.arange(1, 25)[:, None, None] / 24
    for i in range(3):
        target = np.eye(columns(config))[selection(i, config, fmt)] * (3 * 820 / 4096)
        weights[24*i:24*(i+1)] = (1-fraction) * previous + fraction * target
        previous = target
    weights[SAMPLES // 64:] = previous
    synthesis = np.exp(1j * np.pi / 64 * np.outer(k, j - 127.5)) / 64
    outputs = ((weights @ bands) @ synthesis).real
    rows = np.zeros((slots, row_count(fmt), 64))
    for age, taps64 in enumerate(window.reshape(10, 64)):
        start = age % 2 * 64
        rows[age:] += outputs[:slots-age, :, start:start+64] * taps64
    lfe = np.pad(restored[:, -1], (delay, tail - delay))
    return np.column_stack([lfe, rows.transpose(0, 2, 1).reshape(-1, row_count(fmt))]).astype(np.float32)


def endpoints(fmt, layout, profile):
    routing = [float(name == "LFE") for name in isf.LAYOUTS[layout].split()]
    matrices = []
    for index, control in enumerate(isf.ANGULAR):
        if profile == 6:
            virtual = isf.angular_rows(FORMATS[fmt], "7.1.4", 3, control, playback=layout)
            physical = [(30, 0), (-30, 0), (0, 0), None, (110, 0), (-110, 0), (30, 30), (-30, 30)]
            sends = isf.reference(virtual, isf.polar_projection(physical))
        else:
            sends = isf.angular_rows(FORMATS[fmt], layout, profile, control)
        gains = np.array([10**(db / 20) if db is not None else 0 for db in levels(index, fmt)])
        matrices.append(np.array([routing] + sends) * gains[:, None])
    return np.array(matrices)


def render(rows, delay, matrices):
    # Mix the three independently rendered endpoints. Interrupt the first
    # two transitions at their last attained gains.
    t = np.arange(len(rows)) - delay
    weights = np.zeros((len(t), len(EVENTS)))
    for i, (start, duration) in enumerate(EVENTS):
        fraction = np.clip((t - start + 1) / (duration + 1), 0, 1)
        weights[:, i] = fraction
        if i:
            weights[t >= start, :i] = weights[start + delay - 1, :i] * (1 - fraction[t >= start, None])
    return np.einsum("te,etc->tc", weights, rows @ matrices)


def compare(actual, expected, label):
    error = float(np.max(np.abs(actual - expected)))
    assert error < 4e-7, (label, error, np.unravel_index(np.argmax(np.abs(actual - expected)), expected.shape))
    return error


def check_scene(info, frames, config, rate, fmt, offsets, main, owner):
    delay, tail = (1217, 2432) if config >= 3 else (577, 1152)
    assert (info.sample_rate, info.delay_samples, info.tail_samples) == (rate, delay, tail)
    assert (info.programme, info.signal_count, info.source_byte_offset) == (1, row_count(fmt) + 1, offsets[0] + main)
    cursor = -delay
    updates, rows = [], []
    for frame in frames:
        view, data = frame.info(), frame.copy()
        assert view.downmix_known and view.downmix_config == config
        assert view.strict_wrapper and view.eac3_extension_type_a
        assert view.source_byte_offset == offsets[view.access_unit - info.access_unit] + main
        assert data.start_sample == info.start_sample + cursor and data.epoch == info.epoch
        assert data.signal_ids == tuple(range(1, row_count(fmt) + 2))
        assert data.codec_valid == (max(0, -cursor), max(0, min(data.sample_count, SAMPLES - cursor)))
        for update in data.updates:
            if update.activation == "update":
                src = data.sources[update.source_index]
                updates.append((update.begin_sample - info.start_sample, update.ramp_samples, src.source_byte_offset))
        cursor += data.sample_count
        rows.append(np.array(data.planes).T)
    assert updates == [(t, duration, offset + owner) for (t, duration), offset in zip(EVENTS, offsets)
                       for _ in range(row_count(fmt) + 1)]
    assert cursor == SAMPLES + tail - delay
    return np.concatenate(rows)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("library", type=Path)
    parser.add_argument("tables", type=Path)
    parser.add_argument("isf", type=Path)
    parser.add_argument("--file-io", action="store_true",
                        help="also compare each raw programme via a libooa_io 1.8 cursor")
    args = parser.parse_args()
    library = ooa.Library(args.library)
    window = np.array(json.loads(args.tables.read_text())["prot64"])
    taps = {rate: design(window, rate) for rate in RATES}
    isf.TABLES = args.isf.read_text(encoding="ascii")
    matrices = [{(layout, profile): endpoints(fmt, layout, profile)
                 for profile, layouts in TARGETS.items() for layout in layouts} for fmt in range(len(FORMATS))]
    cases = [(fmt, cfg, rate, *stream(rate, cfg, fmt, 3 * i))
             for i, (fmt, cfg, rate) in enumerate(product(range(len(FORMATS)), range(5), RATES))]
    data = b"".join(group for _, _, _, groups, _, _ in cases for group in groups)
    results = []
    offset = 0
    with TemporaryDirectory() as directory, library.decoder(intent="scene", programme=1, native=True) as chain:
        path = Path(directory) / "programmes.ec3"
        events = chain.decode(data[i:i+173] for i in range(0, len(data), 173))
        for index, (fmt, config, rate, groups, main_offset, owner) in enumerate(cases):
            if args.file_io:
                path.write_bytes(b"".join(groups))
            pcm = source(config)
            with library.decoder(intent="base", programme=1, input_mode="access_unit") as base:
                header, *blocks = base.decode(groups)
                roles = ["front_left", "front_right", "centre", "surround_left", "surround_right"]
                if columns(config) == 7:
                    pair = "rear" if config == 1 else "top_front"
                    roles.extend([pair + "_left", pair + "_right"])
                roles.append("lfe")
                mapping = [roles.index(s.name) for s in header.speakers]
                assert sorted(mapping) == list(range(pcm.shape[1]))
                decoded = np.concatenate([np.array(block.planes).T for block in blocks])
                base_error = compare(decoded, pcm[:, mapping], "IMDCT")

            reference = reconstruct(pcm, config, fmt, window, taps[rate])
            with library.decoder(intent="scene", programme=1, input_mode="access_unit", native=True) as single:
                info, *isolated = single.decode(groups)
            offsets = [0, len(groups[0]), len(groups[0]) + len(groups[1])]
            independent = check_scene(info, isolated, config, rate, fmt, offsets, main_offset, owner)
            active = next(events)
            assert active.start_sample == index * SAMPLES and active.access_unit == index * len(groups)
            frames = [next(events) for _ in isolated]
            rows = check_scene(active, frames, config, rate, fmt, [offset + n for n in offsets], main_offset, owner)
            assert rows.tobytes() == independent.tobytes()
            row_error = compare(rows, reference, "JOC")
            assert np.array_equal(rows[:, 0], reference[:, 0])
            highest, lowest, count, silent = 0, float("inf"), 0, 0
            for (layout, profile), matrix in matrices[fmt].items():
                with library.renderer(layout, sample_rate=rate, epoch=active.epoch, profile="oamd",
                                      native_profile=PROFILES[profile]) as renderer:
                    blocks = [renderer.process(frame) for frame in frames]
                    assert all(block.native_profile == profile for block in blocks)
                    actual = np.concatenate([np.array(block.planes).T for block in blocks])
                expected = render(reference, active.delay_samples, matrix)
                highest = max(highest, compare(actual, expected, (fmt, config, rate, layout, profile)))
                if args.file_io:
                    with library.open(path, programme=1, layout=layout, native_profile=PROFILES[profile]) as audio:
                        chunks = [np.array(block.planes).T for block in iter(lambda: audio.read(509), None)]
                        assert audio.frame_count == len(actual) and audio.sample_rate == rate
                        assert np.concatenate(chunks).tobytes() == actual.tobytes(), (fmt, config, rate, layout, profile)
                # The exempt U1 is the only upper input for SR3.1.0.0.
                # With ID 4 both top sides therefore have no sends.
                routed = np.any(matrix, axis=(0, 1))
                assert not actual[:, ~routed].any()
                silent += int(np.count_nonzero(~routed))
                lowest = min(lowest, float(np.abs(actual[:, routed]).max(axis=0).min()))
                count += actual.size
            assert lowest > .001
            results.append(dict(isf=FORMATS[fmt], config=config, rate=rate,
                                base_values=pcm.size, base_error=base_error,
                                signal_values=rows.size, row_error=row_error, speaker_values=count,
                                speaker_error=highest, min_routed_peak=lowest, silent_planes=silent))
            offset += sum(map(len, groups))
            for frame in isolated + frames:
                frame.release()
        assert next(events, None) is None
    renders = len(cases) * len(matrices[0])
    print(json.dumps(dict(inputs=len(cases), renders=renders, cursors=renders if args.file_io else 0,
                          cases=results), indent=2))


if __name__ == "__main__":
    main()
