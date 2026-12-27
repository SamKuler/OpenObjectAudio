#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Reproduce the OOA JOC phase taps from extract_etsi_tables.py's tables.json.

Numerical reference environment: NumPy 2.3.5 (BSD-3-Clause).
"""
import argparse
import json
from pathlib import Path

import numpy as np


def coherent_responses(window, rate):
    """Average the four QMF impulse responses over all 64 input sample phases."""
    # TS 103 420 sections 7.2 / 7.3, dense modulation matrices.
    bands = np.arange(64) + 0.5
    positions = np.arange(128)
    analysis = np.exp(1j * np.pi / 64 * np.outer(positions - 0.5, bands))
    synthesis = np.exp(1j * np.pi / 64 * np.outer(bands, positions - 127.5)) / 64
    # Earliest output at relative time -63. The common origin cancels in the fit.
    responses = np.zeros((4, 63 + 19 * 64))
    for phase in range(64):
        taps = 63 - phase + 64 * np.arange(10)
        encoded = window[taps, None] * analysis[taps % 128]
        upper = -1j * encoded
        upper[:, 0] = 0
        lower = np.zeros_like(encoded)
        lower[:, 0] = encoded[:, 0]
        basis = np.stack([encoded, upper, lower, 1j * lower])
        for age in range(10):
            offset = age * 64
            half = 64 * (age % 2)
            pcm = (basis @ synthesis[:, half:half + 64]).real * window[offset:offset + 64]
            start = 63 - phase + offset
            responses[:, start:start + 640] += pcm.reshape(4, 640) / 64
    return np.fft.rfft(responses, n=rate, axis=1)[:, :1501]


def design(window, rate=48000):
    unity, upper, low_real, low_imag = coherent_responses(window, rate)
    frequency = np.arange(1501)
    # 75.28 Hz transition measured on the ICLForge 7.1.4 known-stem fixture.
    theta = np.pi / 2 * np.sin(np.pi / 2 * np.minimum(frequency / 75.28, 1))
    target = unity * np.exp(-1j * theta) - upper
    # The transition stays in Hz. Each symmetric lag is one 64-sample slot.
    symmetric = np.cos(2 * np.pi / (rate / 64) * np.outer(frequency, np.arange(11)))
    symmetric[:, 1:] *= 2
    columns = np.column_stack([symmetric * low_real[:, None], symmetric * low_imag[:, None]])
    weights = np.linalg.lstsq(np.vstack([columns.real, columns.imag]),
                              np.r_[target.real, target.imag], rcond=None)[0]
    return weights[:11] + 1j * weights[11:]


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tables", type=Path)
    parser.add_argument("--rate", type=int, default=48000, choices=(16000, 22050, 24000, 32000, 44100, 48000))
    args = parser.parse_args()
    taps = design(np.array(json.loads(args.tables.read_text())["prot64"], dtype=float), args.rate)
    print("# slot\treal\timag")
    for d in range(-10, 11):
        value = taps[abs(d)]
        print(f"{d}\t{value.real:.16g}\t{value.imag:.16g}")
