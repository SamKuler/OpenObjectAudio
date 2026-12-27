# SPDX-License-Identifier: Apache-2.0
"""Verify unmodified Subwoofa DTS outputs. See docs/formats/dts-independent.md."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import struct
import subprocess
import tempfile
import wave

import numpy as np

from cli_tests import get_bits
from dts_corpus import unpack
from streams_oracle import worker


def master(rate, blocks, high):
    # Even Q23 values ensure exact integer sum and difference inputs.
    n = 24 * blocks * (64 if high else 32)
    t = np.arange(n)[:, None] / (rate * (2 if high else 1))
    pcm = np.random.default_rng(12277).integers(-350000, 350000, (n, 2), dtype=np.int32)
    pcm += np.rint(7e5 * np.sin(2*np.pi*t*[713, 919]) + 2.5e5 * np.cos(2*np.pi*t*[1011, 739])).astype(np.int32)
    if high:
        pcm += np.rint(5e5 * np.sin(2*np.pi*t*[29117, 31791])).astype(np.int32)
    return pcm & ~1


def packets(data, layer, mode):
    # Observe AMODE and both SUM bits in every original BE16 frame. The
    # external encoder always emits a short header when ExSS is present.
    pos = 0
    while pos < len(data):
        core = data[pos:pos+13]
        assert core[:4] == bytes.fromhex('7ffe8001') and get_bits(core, 60, 6) == mode and not core[12] & 0x30
        n = get_bits(core, 46, 14) + 1
        if layer != 'x96':
            n = (n+3) & ~3
            exss = data[pos+n:pos+n+9]
            assert exss[:4] == bytes.fromhex('64582025') and not get_bits(exss, 42, 1)
            if 'xbr' in layer:
                # The first component is XBR. Table 6-12 stores its
                # channel-set count minus one after the header length.
                first = pos + n + get_bits(exss, 43, 8) + 1
                assert data[first:first+4] == bytes.fromhex('655e315e')
                assert data[first+4] & 3 == int(layer == 'xbr-split')
            n += get_bits(exss, 51, 16) + 1
        yield data[pos:pos+n]
        pos += n
    assert pos == len(data)


def decode(tool, data, mode, rate, roles, skip=0):
    raw, info = worker(tool, mode, data, 'decode', options=('--preroll', str(skip)))
    assert (info['speakers'], info['sample_rate'], info['fallback_units']) == (roles, rate, 0), info
    return np.frombuffer(raw, '<f4').reshape(-1, len(roles)).astype(float) * 2**23


def ffmpeg_pcm(ffmpeg, data, channels, floating=False, core=False):
    opts = ['-cpuflags', '0'] if floating else ['-flags', '+bitexact']
    if core:
        opts.extend(('-core_only', '1'))
    raw = subprocess.check_output([ffmpeg, '-nostdin', '-v', 'error', '-xerror', *opts, '-channel_order', 'coded',
                                   '-f', 'dts', '-i', 'pipe:0', '-f', 'f32le', 'pipe:1'], input=data)
    return np.frombuffer(raw, '<f4').reshape(-1, channels).astype(float) * 2**23


def pair_reference(program, aus, n, channels):
    request = b''.join(struct.pack('=I', len(au)) + au for au in aus)
    raw = subprocess.check_output([program, '--stereo-hd'], input=request)
    rows = np.frombuffer(raw, np.int32).reshape(len(aus), 5 + (channels+2)*n)
    data = rows[:, 5:].reshape(len(aus), -1, n).transpose(0, 2, 1).reshape(-1, channels+2)
    return rows[:, :5], data[:, :2], data[:, 2:]


def snr(x, y):
    return 10*np.log10(np.sum(x.astype(float)**2, axis=0)/np.sum((x-y)**2, axis=0))


def projection(pcm, rate, frequencies):
    t = np.arange(len(pcm))[:, None] / rate
    return 2*np.abs(np.mean(pcm*np.exp(2j*np.pi*t*frequencies), axis=0))


def verify(args, rate, blocks, bitrate, layer):
    high, rear = layer.startswith('x96'), layer.startswith('xxch')
    clock = rate * (2 if high else 1)
    samples = blocks * (64 if high else 32)
    target = master(rate, blocks, high)
    left, right = target.T
    source = np.column_stack(((left+right)//2, (left-right)//2))
    roles = ['FL', 'FR']
    if rear:
        t = np.arange(len(target))[:, None] / rate
        extra = np.rint(6e5*np.sin(2*np.pi*t*[1781, 2491])).astype(np.int32)
        source = np.column_stack((source, extra))
        roles += ['Lsr', 'Rsr']
    streams = [subprocess.check_output([args.encoder, str(rate), str(blocks), str(mode), str(bitrate), layer],
                                       input=source.astype('<i4').tobytes()) for mode in (2, 3)]
    plain, summed = [list(packets(s, layer, mode)) for mode, s in zip((2, 3), streams)]
    # The coded sample data and all the extensions must be identical.
    for a, b in zip(plain, summed, strict=True):
        assert a[:8] == b[:8] and a[8] ^ b[8] == 0x40 and a[9:] == b[9:]
    profile = 'dts-96-24' if layer == 'x96' else 'dts-hra'
    coded, actual = [decode(args.tool, data, profile, clock, roles) for data in streams]
    ff_coded, ff_matrix = [ffmpeg_pcm(args.ffmpeg, data, len(roles)) for data in streams]
    counts, stock, before = pair_reference(args.pairs, summed, samples, len(roles))
    np.testing.assert_array_equal(coded, ff_coded)
    np.testing.assert_array_equal(stock, ff_matrix[:, :2])
    np.testing.assert_array_equal(actual, before)
    np.testing.assert_array_equal(decode(args.tool, streams[1], profile, clock, roles, 7), actual[7*samples:])
    main = actual[:, :2]
    # Count simultaneously active bands in each channel and AU.
    xbr = np.all(counts[:, :2] > 0, axis=1)
    x96 = np.all(counts[:, 2:4] > 0, axis=1)
    active = counts[:, 4] > 0
    if 'xbr' in layer:
        active &= xbr
    if high:
        active &= x96
    if rear:
        active &= np.all(np.any(actual[:, 2:].reshape(-1, samples, 2), axis=1), axis=1)
        np.testing.assert_array_equal(actual[:, 2:], ff_matrix[:, 2:])
    # Dts96Encoder::finish emits one additional drain frame.
    windows = len(target) // samples
    assert len(summed) == windows + int(high)
    assert np.all(active[:windows]), counts
    delta = np.abs(stock-main)
    record = dict(rate=clock, blocks=blocks, bitrate=bitrate, layer=layer, aus=len(summed),
                  sha256=[hashlib.sha256(s).hexdigest() for s in streams], samples=actual.size,
                  active_aus=int(active.sum()), xbr_changes=counts[:, :2].sum(axis=0).tolist(),
                  x96_upper=counts[:, 2:4].sum(axis=0).tolist(),
                  stock_diff=int(np.count_nonzero(delta)), stock_peak_q23=float(delta.max()))
    # The X96 analysis bank compensates its delay. The base encoder
    # reports 480 frames. Exclude the analysis and synthesis tails.
    lag = 0 if high else 480
    keep = slice(2048+lag, len(target)-2048+lag)
    expected = target[2048:-2048]
    master_db = snr(expected, main[keep])
    record['master_db'] = master_db.tolist()
    if rear:
        rear_db = snr(extra[2048:-2048], actual[keep, 2:])
        assert min(rear_db) > 45, rear_db
        record['rear_db'] = rear_db.tolist()
        # Stock dcadec and FFmpeg bypass their matrix with XXCH active.
        np.testing.assert_array_equal(stock, coded[:, :2])
    if high:
        levels = projection(main[keep], clock, [29117, 31791])
        assert np.all(np.abs(levels / 5e5 - 1) < .1), levels
        record['upper_amplitude'] = levels.tolist()
    if 'xbr' in layer:
        base = 'dts-96-24' if high else 'dts-core'
        raw, restored = [decode(args.tool, data, base, clock, roles[:2]) for data in streams]
        # Adding the correction to L/R instead of M/S gives the other
        # processing order, up to fixed-point filter rounding.
        correction = coded[:, :2] - raw
        late = restored + correction
        early = restored + correction @ np.array([[1, 1], [1, -1]])
        core_db, late_db = snr(expected, restored[keep]), snr(expected, late[keep])
        models = [snr(main, early), snr(main, late)]
        assert min(models[0] - models[1]) > 10, models
        record.update(base_db=core_db.tolist(), late_db=late_db.tolist(), order_db=np.array(models).tolist())
        if not high:
            assert min(master_db) > 60 and min(master_db - np.maximum(core_db, late_db)) > 10, record
    return record


def cases():
    for blocks in (16, 32):
        for rate in (32000, 44100, 48000):
            for layer in ('xbr', 'xbr-split', 'xxch', 'xxch+xbr'):
                for factor in (8, 16):
                    yield rate, blocks, rate*factor, layer
            if rate != 32000:
                for layer in ('x96', 'x96+xbr'):
                    yield rate, blocks, 1509000 if rate == 48000 else 1411200, layer


# Source labels in the external encoder, followed by native OOA roles.
EXTRA = {
    '5.1': ([], []),
    '6.1-discrete': (['Cs'], ['BC']),
    '7.1-ls-rs-lsr-rsr': (['Lsr', 'Rsr'], ['Lsr', 'Rsr']),
    '7.1-side-rear': (['Lsr', 'Rsr'], ['Lsr', 'Rsr']),
    '7.1-wide': (['Lw', 'Rw'], ['WL', 'WR']),
    '7.1-height': (['Lh', 'Rh'], ['TFL', 'TFR']),
    '7.1-height-side': (['Lhs', 'Rhs'], ['TML', 'TMR']),
    '7.1-cs-ch': (['Cs', 'Ch'], ['BC', 'TFC']),
    '7.1-cs-oh': (['Cs', 'Oh'], ['BC', 'TC']),
}


def encode_file(cli, profile, layout, rate, bitrate, inputs, source, options=()):
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp)
        output = path / ('hra.dtshd' if profile == 'dtshd-hra' else 'input.dts')
        command = [cli.resolve(), 'encode', '--engine', 'native', '--threads', '1',
                   '--dest', 'bluray-primary', '--stream', profile, '--layout', layout,
                   '--sample-rate', str(rate), '--bitrate', str(bitrate), '-o', output, *options]
        for ch, pcm in zip(inputs, source.T, strict=True):
            name = path / (ch + '.wav')
            with wave.open(str(name), 'wb') as wav:
                wav.setparams((1, 3, rate, 0, 'NONE', ''))
                wav.writeframes(pcm.astype('<i4').view('u1').reshape(-1, 4)[:, :3].tobytes())
            command.extend(('--input', f'{ch}={name}'))
        # Run the native CLI with no helper binaries on its search path.
        run = subprocess.run(command, env=dict(os.environ, PATH=''), capture_output=True)
        if run.returncode:
            raise RuntimeError((profile, layout, rate, bitrate, run.stderr.decode()))
        data = output.read_bytes()
        return data, unpack(output) if profile == 'dtshd-hra' else None


def multichannel(args, profile, layout, rate, bitrate, alternate=False):
    sides = layout == '7.1-side-rear'
    surround = ['Lss', 'Rss'] if sides else ['Ls', 'Rs']
    inputs = ['L', 'R', 'C', 'LFE', *surround, *EXTRA[layout][0]]
    roles = ['FL', 'FR', 'FC', 'LFE', *surround, *EXTRA[layout][1]]
    count = len(inputs)
    # At 48 kHz use probes that change phase each frame. At 96 kHz
    # complete an integer number of cycles per frame in both bands.
    if (rate == 48000) != alternate:
        primary = 211 + 187*np.arange(count)
        upper = 26743 + 937*np.arange(count)
    else:
        primary = 375*(1+np.arange(count))
        upper = 27000 + 750*np.arange(count)
    primary[3] = 53
    t = np.arange(rate//2)/rate
    source = np.sin(2*np.pi*t[:, None]*primary)*570000
    if rate == 96000:
        source += np.sin(2*np.pi*t[:, None]*upper)*177000*(np.arange(count) != 3)
    data, title = encode_file(args.cli, profile, layout, rate, bitrate, inputs, source)
    mode = profile.replace('dtshd', 'dts')
    actual = decode(args.tool, data, mode, rate, roles)
    if title:
        assert title.rate == rate and title.units * title.block == len(actual)
        assert title.length == len(t) and title.delay + title.length <= len(actual)
        data = title.stream
        np.testing.assert_array_equal(actual, decode(args.tool, data, mode, rate, roles))
    # FFmpeg's coded order follows ascending DTS speaker bits, including
    # LFE1 before Lss/Rss but after Ls/Rs.
    order = [1, 2, 0, 3, 6, 7, 4, 5] if sides else [1, 2, 0, 5, 3, 4, *range(6, count)]
    ref = ffmpeg_pcm(args.ffmpeg, data, count)[:, order]
    full = np.arange(count) != 3
    np.testing.assert_array_equal(actual[:, full], ref[:, full])
    fixed_peak = np.max(abs(actual[:, 3] - ref[:, 3]))
    if profile == 'dts-es':
        ref = ffmpeg_pcm(args.ffmpeg, data, count, floating=True)[:, order]
        assert np.max(abs(actual[:, 3] - ref[:, 3])) < 2
    else:
        assert fixed_peak == 0
    # One low probe in each supplied stem and a second above 24 kHz
    # in each full-band 96 kHz stem. Check the physical channel identity.
    mid = actual[rate//8:3*rate//8]
    levels = projection(mid, rate, primary)
    assert np.all(abs(levels[full]/570000 - 1) < .1), levels
    # ES and Core use the D.8 interpolator. HRA and 96/24 use the
    # separate fixed response. Compare the same encoded LFE with both.
    core_roles = ['FL', 'FR', 'FC', 'LFE', 'Ls', 'Rs']
    base = decode(args.tool, data, 'dts-core', 48000, core_roles)
    bass = ffmpeg_pcm(args.ffmpeg, data, 6, floating=True, core=True)[:, 5]
    base_peak = np.max(np.abs(bass-base[:, 3]))
    assert base_peak < 2, base_peak
    if profile == 'dts-es':
        np.testing.assert_array_equal(actual[:, 3], base[:, 3])
    bins = np.fft.rfftfreq(len(mid), 1/rate)
    assert abs(bins[np.argmax(abs(np.fft.rfft(mid[:, 3])))] - 53) <= rate/len(mid)
    hf = []
    if rate == 96000:
        hf = projection(mid[:, full], rate, upper[full]).tolist()
        assert np.all(np.abs(np.array(hf)/177000 - 1) < .1), hf
    return dict(profile=profile, layout=layout, rate=rate, kbps=bitrate, roles=roles,
                sha256=hashlib.sha256(data).hexdigest(), samples=actual.size, levels=levels.tolist(),
                upper=hf, lfe_fixed_peak=fixed_peak, core_lfe_peak=base_peak,
                lfe_peak=np.max(abs(actual[:, 3]-ref[:, 3])))


def layouts():
    yield 'dts-es', '6.1-discrete', 48000, 1509
    yield 'dts-96-24', '5.1', 96000, 1509
    for layout in EXTRA:
        yield 'dtshd-hra', layout, 48000, 2046
        yield 'dtshd-hra', layout, 48000, 4000
        yield 'dtshd-hra', layout, 96000, 4224


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tool', type=Path)
    parser.add_argument('encoder', type=Path)
    parser.add_argument('pairs', type=Path)
    parser.add_argument('--ffmpeg', default='ffmpeg')
    parser.add_argument('--cli', type=Path, help='also verify original multichannel Subwoofa files')
    args = parser.parse_args()
    os.environ['RAYON_NUM_THREADS'] = '1'
    for case in cases():
        print(json.dumps(verify(args, *case)), flush=True)
    if args.cli:
        for case in layouts():
            print(json.dumps(multichannel(args, *case)), flush=True)
