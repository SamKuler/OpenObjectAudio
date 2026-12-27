# SPDX-License-Identifier: Apache-2.0
"""Self-authored ACE full mixes with signed stereo rendering exceptions."""
import dts_ace as ace


# Table 7-28 full-band rows C, L, R, Ls, Rs. The coded mono streams
# deliberately put the right channel first and the centre second.
FRONTS_SPLIT = ("lfe", "front_right", "centre", "front_left", "surround_left", "surround_right")
SURROUNDS_SPLIT = ("lfe", "surround_right", "centre", "surround_left", "front_left", "front_right")
FIRST = ((54, 54), (60, 0), (0, 60), (-54, 0), (0, 54))
SECOND = ((-54, 54), (0, -60), (60, 0), (0, 0), (-60, 0))


def metadata(layout, rows, *, gain=None, smoothing=0, extend=False, centre=None):
    # AP zero, no inline L&D, representation 0, REM present.
    bits = "00000" + layout + "1" + ace.gain_bits(gain)
    # Table 7-36. Private, signed matrix with 12-bit LR mask.
    bits += "0" + ("00" if centre is None else "01") + "10" + f"{2:012b}" + str(int(extend))
    for left, right in rows:
        bits += str(int(bool(right))) + str(int(bool(left)))
        for code in (left, right):
            if code:
                bits += f"{int(code < 0)}{abs(code):06b}"
    if centre is not None:
        # Unsigned centre bus. None omits a coefficient, zero transmits code 0.
        bits += "00" + f"{1:012b}" + "1"
        for code in centre:
            bits += "0" if code is None else f"1{code:06b}"
    bits += "0" if smoothing is None else f"11{smoothing:05b}"
    return b"\x01" + ace.pack(bits)


def sync(rows=FIRST, **options):
    return ace.split_pair(1, False, metadata=metadata("0011", rows, **options))


def mono_lfe():
    # Composition 10: LFE followed by a single full-band stream.
    lfe = ace.pack("0" * 9 + "111" + "00000010" * 16)
    mono = ace.spectral(False, False)
    bits = "11011000" + "11111110" + "100100" + "00"
    bits += f"{len(lfe):05b}" + ace.payload_size(len(mono))
    info = metadata("1110" + f"{9:016b}", [(60, -54)], extend=True)
    return ace.wrap(ace.pack(bits) + lfe + mono, info)
