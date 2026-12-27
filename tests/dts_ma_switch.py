# SPDX-License-Identifier: Apache-2.0
"""Cross-asset MA history and re-entry. See docs/formats/dts-independent.md."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import tempfile

import numpy as np

from cli_tests import get_bits, wav_payload
from dts_reference import PLAYBACK_ORDER
from dts_reference_mix import BED, Q15, TO_PLAYBACK
from dts_reference_programmes import core
from streams_oracle import worker

AUS = 60
SAMPLES = 512
# Two schedules. Each runs with all Core frames embedded, then with
# ID 0 alternating between embedded and separate Core substreams.
MASKS = (3, 7, 6, 5, 6, 3, 5, 7)
LEVELS = [Q15[code] for code in (61, 55, 49, 43)]


def signal(track, count):
    # Stagger the broadband intervals so each peak buffer has its own
    # acquisition time. Keep the rest of each channel audible too.
    t = np.arange(AUS*SAMPLES)[:, None]
    ch = np.arange(count)[None, :]
    phase = (t*(11 + track*5 + ch*4) + 29*ch + 13*track) % 2048
    triangle = (abs(phase - 1024) - 512)*(151 + 47*ch + track*31)
    noise = np.random.default_rng(51142 + track).integers(-2**20, 2**20, triangle.shape)
    window = (t//SAMPLES + 2*track) % 20
    return np.where((window >= 11) & (window < 18), noise, triangle)


def prepare(args, root):
    beds = []
    for track, width in enumerate((8, 8, 12)):
        source = signal(track, width)
        (root / f'in{track}.s32').write_bytes((source << 8).astype('<i4').tobytes())
        if width == 12:
            source[:, [0, 1, 4, 5]] += (source[:, 8:]*23170 + 16384) >> 15
        beds.append(source[:, PLAYBACK_ORDER[:8]].reshape(AUS, SAMPLES, 8))
    traces = subprocess.check_output([args.encoder, root], text=True).splitlines()
    tracks = np.array([line.split()[3:] for line in traces if line.startswith('track ')], dtype=np.int64)
    offsets = np.array([line.split()[-1] for line in traces if line.startswith('mix ')], dtype=np.int64)
    return np.array(beds), tracks.reshape(3, AUS, 6), offsets.reshape(4, AUS)


def metadata(track, stream, src, target, tool):
    positions, direct, offsets, delays, lengths, transferred = src.T
    # Locate every sync without consulting OOA's parser. Concatenated
    # XLL payload equality was checked by the independent writer.
    starts = lengths.cumsum() - lengths
    before = transferred.cumsum() - transferred
    sync = np.searchsorted(starts, before)
    present = starts[sync] < before + transferred
    np.testing.assert_array_equal(offsets, np.where(present, starts[sync] - before, -1))
    np.testing.assert_array_equal(delays, np.where(present, sync - np.arange(AUS), 0))
    arrived = np.searchsorted(before + transferred, starts, side='right')
    assert np.any(~present) and max(delays) >= 2 and np.all(arrived <= np.arange(AUS))
    # The first XLL set is C L R LFE Lss Rss. A clear bit selects
    # Core prediction for that channel on that particular frame.
    residual = (direct[:, None] & (1 << np.array([1, 2, 0, 3, 4, 5]))) == 0
    assert np.any(residual) and np.any(np.diff(direct))
    for pos in positions:
        header = stream[pos:pos+22]
        assert not header[4] & 2 and get_bits(header, 60, 6) == 9
        assert not header[12] & 0x30 and not get_bits(header, 161, 15)
    raw, info = worker(tool, 'dts-xll-core', stream, 'decode')
    assert info['speakers'] == list(BED) and info['fallback_units'] == 0
    np.testing.assert_array_equal(np.frombuffer(raw, '<f4')*2**23, target.flatten())
    print(json.dumps(dict(source=track, sha256=hashlib.sha256(stream).hexdigest(), samples=target.size,
                          delays=delays.tolist(), continuations=int(sum(~present)), direct=direct.tolist(),
                          residual_channels=int(residual.sum()), switches=int(np.count_nonzero(np.diff(direct))))))
    return sync, arrived, residual


def predictor(ffmpeg, stream, count):
    # The 7.1 beds use inverse scale 92682 in their six-channel set.
    # Round and clip each of the two Core references before differencing.
    samples = np.array(core(ffmpeg, stream, count), dtype=np.int64).reshape(count, SAMPLES, 6)
    return np.clip(((samples >> 8)*92682 + 32768) >> 16, -2**23, 2**23 - 1)


def matrix(i, track):
    # DTS speaker-group order to playback order. One destination per input.
    m = np.zeros((8, 8), dtype=np.int64)
    for src in range(8):
        m[src, (src+track+2*i) % 8] = LEVELS[(i+track+src) % 4]
    return m[list(TO_PLAYBACK), :][:, list(TO_PLAYBACK)]


def mixed(beds, masks, begin):
    # Evaluate C.7 at each sample. Each stage writes a float32 result.
    # The first AU in a new role starts with its own gains.
    ticks = beds.shape[2]
    t = np.arange(ticks)[:, None]
    result = []
    previous = []
    for i in range(begin, len(masks)):
        active = [j for j in range(3) if masks[i] & (1 << j)]
        main = active[0]
        gain = LEVELS[(i+main) % 4]
        old = LEVELS[(i-1+main) % 4] if previous[:1] == active[:1] else gain
        ramp = ((ticks-t)*old + t*gain + ticks//2)//ticks
        pcm = (beds[main, i]*ramp/32768).astype(np.float32)
        for track in active[1:]:
            current = matrix(i, track)
            prior = matrix(i-1, track) if track in previous[1:] else current
            coeff = ((ticks-t[:, :, None])*prior + t[:, :, None]*current + ticks//2)//ticks
            send = (beds[track, i, :, None, :] @ coeff)[:, 0, :]
            pcm = (pcm.astype(float) + send/32768).astype(np.float32)
        result.append(pcm)
        previous = active
    return np.array(result)


def snapshots(library, units, masks, expected):
    import ooa

    reader = ooa.Library(library).dts_reader(input_mode='access_unit', presentation='native_exss_mix_v1',
                                            exss_presentation=0)
    offset = epoch = 0
    try:
        for i, au in enumerate(units):
            if i and masks[i] & ~masks[i-1]:
                epoch += 1
                copy = reader.clone(epoch)
                reader.close()
                reader = copy
            buf = bytearray(au)
            used, frame = reader.push(buf)
            buf[:] = bytes(len(buf))
            with frame:
                h, d = frame.info(), frame.dts_info()
                assert (h.epoch, h.access_unit, h.start_sample, h.source_byte_offset) == (epoch, i, i*SAMPLES, offset)
                assert (h.sample_count, used, d.access_unit_bytes) == (SAMPLES, len(au), len(au))
                assert (d.exss_asset_mask, d.exss_xll.asset_mask, d.exss_xll.core_mask) == (masks[i], masks[i], 0)
                np.testing.assert_array_equal(np.array(frame.copy().planes).T*2**23, expected[i])
            offset += used
        assert reader.finish() == ooa.END
    finally:
        reader.close()
    return epoch


def seek(cli, root, stream, skip, expected):
    length = len(expected)*SAMPLES
    cuts = ((length-131, 131), (1019, 537), (0, 703), (1019, 537))
    path, ranges, wav = (root / name for name in ('cut.dts', 'ranges', 'out.wav'))
    path.write_bytes(stream)
    ranges.write_text(''.join(f'{pos} {n}\n' for pos, n in cuts))
    subprocess.run([cli, 'render', path, '--dts-native-mix', '--dts-start-at-xll', '--presentation', '0',
                    '--target', '7.1', '--interval', '512', '--ranges', ranges, '--overwrite', '-o', wav],
                   check=True, stdout=subprocess.DEVNULL)
    hdr, _, *stats = map(json.loads, wav.with_suffix('.wav.jsonl').read_text().splitlines())
    assert hdr.get('xll_preroll_aus', 0) == skip and hdr['decoded_samples'] == length
    assert stats[0]['checkpoint_frame'] > 0
    wanted = np.concatenate([expected.reshape(-1, 8)[pos:pos+n] for pos, n in cuts])
    np.testing.assert_array_equal(np.frombuffer(wav_payload(wav), '<f4')*2**23, wanted.flatten())
    return wanted.size


def verify(args, root):
    beds, tracks, positions = prepare(args, root)
    sources = [(root / f'source{j}.dts').read_bytes() for j in range(3)]
    streams = [(root / f'mix{v}.dts').read_bytes() for v in range(4)]
    due, arrived, residual = zip(*(metadata(j, sources[j], tracks[j], beds[j], args.tool) for j in range(3)))
    warm = [predictor(args.ffmpeg, stream, AUS) for stream in sources]
    different = 0
    for begin in range(AUS):
        current = beds.copy()
        if begin:
            for j, stream in enumerate(sources):
                cold = predictor(args.ffmpeg, stream[tracks[j, begin, 0]:], AUS-begin)
                current[j, begin:, :, :6] += (cold-warm[j][begin:])*residual[j][begin:, None, :]
        for v, stream in enumerate(streams):
            masks = [MASKS[(i+v//2) % len(MASKS)] for i in range(AUS)]
            first = next(i for i in range(begin, AUS)
                         if all(i >= due[j][begin] or not masks[i] & (1 << j) for j in range(3)))
            wanted = mixed(current, masks, begin)[first-begin:]
            suffix = stream[positions[v, begin]:]
            data, info = worker(args.tool, 'dts-mix', suffix, 'decode',
                                options=('--presentation', '0', '--preroll', str(first-begin)))
            assert info['fallback_units'] == 0 and info['speakers'] == list(BED)
            np.testing.assert_array_equal(np.frombuffer(data, '<f4')*2**23, wanted.flatten())
            record = dict(variant=v, begin=begin, first=first, samples=wanted.size)
            if begin:
                # Keep the same cold matrix ramp, but omit Core history
                # correction. A difference must reach the mixed PCM too.
                uncorrected = mixed(beds, masks, begin)[first-begin:]
                record['adjusted'] = int(np.count_nonzero(wanted != uncorrected))
                different += record['adjusted']
            else:
                returns = [(i, j) for i in range(1, AUS) for j in range(3)
                           if masks[i] & ~masks[i-1] & (1 << j)]
                prefetched = [(i, j) for i, j in returns if not masks[arrived[j][i]] & (1 << j)]
                assert prefetched
                record.update(sha256=hashlib.sha256(stream).hexdigest(), returns=len(returns),
                              sent_while_inactive=prefetched)
                if args.library:
                    units = [stream[a:b] for a, b in zip(positions[v], [*positions[v, 1:], len(stream)])]
                    record['clones'] = snapshots(args.library, units, masks, wanted)
            if args.cli and begin in (0, 5, 9, 14, 17, 39, 48):
                record['seek'] = seek(args.cli, root, suffix, first-begin, wanted)
            print(json.dumps(record), flush=True)
    assert different, 'no Core history differences reached a mixed output'


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tool', type=Path)
    parser.add_argument('encoder', type=Path)
    parser.add_argument('--ffmpeg', default='ffmpeg')
    parser.add_argument('--library', type=Path)
    parser.add_argument('--cli', type=Path)
    sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'python'))
    with tempfile.TemporaryDirectory() as tmp:
        verify(parser.parse_args(), Path(tmp))
