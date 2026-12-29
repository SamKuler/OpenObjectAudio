# SPDX-License-Identifier: Apache-2.0
"""Verify the DTS decoder against pre-encode PCM from fixtures/dts_reference.rs.

python3 -B tests/dts_reference.py build/ooa_streams /path/to/vectors [--cli build/ooa]
"""

import argparse
import json
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

from cli_tests import wav_payload
from streams_oracle import worker


WAV_51 = ('FL', 'FR', 'FC', 'LFE', 'Ls', 'Rs')
WAV_71 = ('FL', 'FR', 'FC', 'LFE', 'Lsr', 'Rsr', 'Lss', 'Rss')
WAV_714 = WAV_71 + ('TFL', 'TFR', 'TBL', 'TBR')
# The source WAV orders rear before side. Output uses side before rear.
PLAYBACK_ORDER = (0, 1, 2, 3, 6, 7, 4, 5, 8, 9, 10, 11)


def compare(tool, directory, name, source_roles, *, reference=None, units=24, bed=False, preroll=0,
            programme=None):
    mode = 'dts-bed' if bed else 'dts'
    reference = reference or name
    profile = 'hd_ma_x' if name.startswith('x_') else 'hd_ma'
    with tempfile.TemporaryDirectory() as work:
        output = Path(work) / 'decoded.f32le'
        options = ['--preroll', str(preroll)] if preroll else []
        if programme is not None:
            mode, profile = 'dts-fixed-heights', 'native_fixed_heights'
            options += ['--presentation', str(programme)]
        info = json.loads(subprocess.check_output(
            [tool, 'decode', mode, directory / f'{name}.dts', output, *options]))
        actual = output.read_bytes()

    channels = len(source_roles)
    units -= preroll
    fields = dict(format='f32le', sample_rate=48000, access_units=units, frames=units * 512,
                  channels=channels, backend_profile=profile, fallback_units=0,
                  height_units=units if source_roles == WAV_714 else 0)
    if preroll:
        fields['preroll_units'] = preroll
    if programme is not None:
        fields.update(presentation=programme, asset_index=1 - programme,
                      speakers=[source_roles[c] for c in PLAYBACK_ORDER])
        name += f' programme {programme}'
    roles = info['speakers']
    if sorted(roles) != sorted(source_roles) or any(info.get(k) != v for k, v in fields.items()):
        raise AssertionError(f'{name} unexpected presentation {info}')

    pcm = (directory / f'{reference}.s32le').read_bytes()[preroll * 512 * channels * 4:]
    size = fields['frames'] * channels * 4
    if len(pcm) != size or len(actual) != size:
        raise AssertionError(f'{name} expected {size} bytes, source {len(pcm)}, output {len(actual)}')
    order = [source_roles.index(role) for role in roles]
    floats = struct.Struct(f'<{channels}f')
    for frame, row in enumerate(struct.iter_unpack(f'<{channels}i', pcm)):
        expected = floats.pack(*(row[i] / (1 << 31) for i in order))
        offset = frame * floats.size
        decoded = actual[offset:offset + floats.size]
        if decoded != expected:
            first = next(i for i, pair in enumerate(zip(decoded, expected)) if pair[0] != pair[1])
            raise AssertionError(f'{name} PCM mismatch at frame {frame}, speaker {roles[first // 4]}')
    print(f'{name} {channels} channels, preroll {preroll} AUs, {size} bytes exact')
    return actual


def spatial_pair(tool, cli, directory, segments):
    name = f'x_pair_{segments}'
    # The same two masters are used at every partition count. Verify
    # the actual order and geometry before comparing the selected PCM.
    directory_rows = subprocess.check_output([tool, 'inspect', 'dts', directory / f'{name}.dts']).splitlines()
    observed = [[(a['index'], a['component_mask'], a['xll_segments']) for a in json.loads(row)['assets']]
                for row in directory_rows]
    assets = [(0, 0x200, 2), (1, 0x200, segments)]
    if observed != [assets, assets[::-1]] * 4:
        raise AssertionError(f'{name} unexpected XLL assignment: {observed}')
    for programme, reference in enumerate(('x_heights', 'x_full')):
        expected = compare(tool, directory, name, WAV_714, reference=reference, units=8, programme=programme)
        if cli:
            with tempfile.TemporaryDirectory() as work:
                out = Path(work) / 'master.wav'
                subprocess.run([cli, 'render', directory / f'{name}.dts', '--dts-native-fixed-heights',
                                '--presentation', str(programme), '--target', '7.1.4', '-o', out], check=True)
                if wav_payload(out) != expected:
                    raise AssertionError(f'{name} programme {programme}: 7.1.4 render differs from master')


def indexed_units(tool, path):
    stream = path.read_bytes()
    lines = subprocess.check_output([tool, 'inspect', 'dts', path]).splitlines()
    index = [json.loads(line) for line in lines]
    units = [stream[u['offset']:u['offset'] + u['bytes']] for u in index]
    if len(units) != 24 or b''.join(units) != stream:
        raise AssertionError(f'{path} unexpected access-unit boundaries')
    return units, index


def seek_master(tool, library, directory, name, channels):
    packets, index = indexed_units(tool, directory / f'{name}_smooth.dts')
    master = (directory / f'{name}.s32le').read_bytes()
    order = PLAYBACK_ORDER[:channels]
    rows = list(struct.iter_unpack(f'<{channels}i', master))
    expected = [tuple(tuple(row[ch] / (1 << 31) for row in rows[i:i+512]) for ch in order)
                for i in range(0, len(rows), 512)]
    seeks = decoded = 0
    with library.dts_reader(input_mode='access_unit', presentation='auto') as reader:
        for begin in range(len(packets)):
            # A continuation requires a later sync. A cold start inside a
            # stream also needs at least one AU to prime the Core filters.
            sync = next((i + entry['assets'][0]['xll_delay_frames'] for i, entry in enumerate(index)
                         if i >= begin and 'xll_sync_offset' in entry['assets'][0]), len(index))
            earliest = max(begin + 1, sync) if begin else sync
            for first in reversed(range(earliest, len(packets))):
                reader.reset(start_sample=first*512, source_byte_offset=index[first]['offset'])
                for packet in packets[begin:first]:
                    reader.preroll(packet)
                seeks += 1
                for i in range(first, len(packets)):
                    consumed, frame = reader.push(packets[i])
                    if consumed != len(packets[i]) or frame is None:
                        raise AssertionError(f'{name} AU {i} missing after preroll {begin}..{first}')
                    with frame:
                        info, details = frame.info(), frame.dts_info()
                        if ((info.start_sample, info.source_byte_offset, info.sample_count)
                                != (i*512, index[i]['offset'], 512)
                                or bool(details.standard_heights) != (channels == 12)
                                or details.compatibility_fallback):
                            raise AssertionError(f'{name} AU {i} unexpected timing or presentation')
                        if tuple(map(tuple, frame.copy().planes)) != expected[i]:
                            raise AssertionError(f'{name} AU {i} differs after preroll {begin}..{first}')
                    decoded += 1
    if seeks < len(packets) or not any('xll_sync_offset' not in u['assets'][0] for u in index):
        raise AssertionError(f'{name} expected full coverage and cross-AU prefetch')
    print(f'{name}: {seeks} seeks, {decoded} AUs, {decoded * 512 * channels} samples exact')


def cold_starts(tool, directory, packets):
    # The six Core-derived feeds come first in playback order. They have
    # the same cold-start delta in the folded bed and the unfolded master.
    delta = list(struct.iter_unpack('<6i', (directory / 'x_714_24_delta.q23le').read_bytes()))
    if len(delta) != 512 * len(packets) or not all(any(row[c] for row in delta) for c in range(6)):
        raise AssertionError('expected a synthesis-history difference on every Core feed')

    for mode, name, roles in [('dts', 'x_714_24', WAV_714), ('dts-bed', 'x_714_24_fold71', WAV_71)]:
        channels = len(roles)
        order = PLAYBACK_ORDER[:channels]
        master = (directory / f'{name}.s32le').read_bytes()
        sample = struct.Struct(f'<{channels}f')
        warm, cold = bytearray(), bytearray()
        if len(master) != len(delta) * sample.size:
            raise AssertionError(f'{name} master and Core history have different frame counts')
        for row, change in zip(struct.iter_unpack(f'<{channels}i', master), delta):
            values = [row[i] >> 8 for i in order]
            warm.extend(sample.pack(*(v / 2**23 for v in values)))
            for i, offset in enumerate(change):
                values[i] += offset
            cold.extend(sample.pack(*(v / 2**23 for v in values)))

        block = sample.size * 512
        total = 0
        for begin in range(1, len(packets)):
            pcm, info = worker(tool, mode, b''.join(packets[begin:]), 'decode')
            units = len(packets) - begin
            fields = dict(backend_profile='hd_ma_x', access_units=units, height_units=units if mode == 'dts' else 0,
                          fallback_units=0, speakers=[roles[i] for i in order], frames=units * 512,
                          sample_rate=48000, channels=channels, format='f32le')
            if any(info.get(k) != v for k, v in fields.items()) or len(pcm) != units * block:
                raise AssertionError(f'{mode} cold start at AU {begin}: unexpected presentation {info}')
            # Only the first synthesis window lacks the preceding AU.
            end = (begin + 1) * block
            expected = cold[begin * block:end] + warm[end:]
            if pcm != expected:
                at = next(i for i, (a, b) in enumerate(zip(pcm, expected)) if a != b)
                frame, ch = divmod(at // 4, channels)
                raise AssertionError(f"{mode} cold start at AU {begin}: frame {frame}, {info['speakers'][ch]}")
            total += len(pcm) // 4
        print(f'{mode}: {len(packets) - 1} cold starts, {total} channel samples exact')


def reject(tool, label, units):
    with tempfile.TemporaryDirectory() as work:
        src = Path(work) / f'{label}.dts'
        dst = Path(work) / 'decoded.f32le'
        src.write_bytes(b''.join(units))
        result = subprocess.run([tool, 'decode', 'dts', src, dst], capture_output=True)
        if result.returncode != 1 or dst.exists():
            raise AssertionError(f'{label} expected a decode failure with no PCM file, got {result}')
        print(f'{label} rejected, no PCM file')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tool', type=Path)
    parser.add_argument('directory', type=Path)
    parser.add_argument('--library', type=Path, help='also test automatic heights via the C reader and Python')
    parser.add_argument('--cli', type=Path, help='also compare QuickTime edits and range reads with the masters')
    args = parser.parse_args()
    tool = args.tool.resolve()
    for layout, roles in [('51', WAV_51), ('71', WAV_71)]:
        for bits in (16, 24):
            compare(tool, args.directory, f'ma_{layout}_{bits}', roles)
    compare(tool, args.directory, 'ma_71_24_smooth', WAV_71, reference='ma_71_24')
    compare(tool, args.directory, 'ma_71_24_smooth', WAV_71, reference='ma_71_24', preroll=12)
    for name in ('x_714_24', 'x_714_24_smooth'):
        compare(tool, args.directory, name, WAV_714, reference='x_714_24')
        compare(tool, args.directory, name, WAV_71, reference='x_714_24_fold71', bed=True)
    if args.library:
        sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'python'))
        import ooa
        lib = ooa.Library(args.library)
        for name, channels in (('ma_71_24', 8), ('x_714_24', 12)):
            seek_master(tool, lib, args.directory, name, channels)
    for exponent in range(1, 9):
        compare(tool, args.directory, f'x_segments_{1 << exponent}', WAV_714,
                reference='x_heights', units=8)
        spatial_pair(tool, args.cli, args.directory, 1 << exponent)

    x, _ = indexed_units(tool, args.directory / 'x_714_24.dts')
    ma, _ = indexed_units(tool, args.directory / 'ma_71_24.dts')
    cold_starts(tool, args.directory, x)
    reject(tool, 'missing-heights', x[:12] + [ma[12]] + x[13:])

    if args.cli:
        from dts_reference_mov import verify_mov
        verify_mov(args.cli.resolve(), args.directory)
