# SPDX-License-Identifier: Apache-2.0
"""ISO BMFF coded-order audio fixtures for ordinary and fragmented tracks."""
import json
from pathlib import Path
from struct import pack
import subprocess
import tempfile
import unittest


def words(*values):
    return pack(f'>{len(values)}I', *values)


def box(name, body):
    return words(len(body) + 8) + name + body


def full(name, body, flags=0):
    return box(name, words(flags) + body)


FTYP = box(b'ftyp', b'iso6' + words(0) + b'iso6isom')
MATRIX = words(65536, 0, 0, 0, 65536, 0, 0, 0, 1 << 30)


def movie(frames, deltas, codec, boxes, *, scale, sync=None, start=None,
          offset_delta=0, external=False, compact=False, channels=0,
          edits=None, movie_scale=None, edit_version=0):
    """An unrelated track precedes the selected track. start selects fragmented storage."""
    if sync is None:
        sync = [True] * len(frames)
    duration = sum(deltas)
    # The default edit omits the first sample from playback, but inspection
    # and coded-order export should still include it.
    if edits is None:
        edits = [] if len(frames) < 2 else [(duration - deltas[0], deltas[0])]
    clock = scale if movie_scale is None else movie_scale
    length = sum(d for d, _ in edits) if edits else duration * clock // scale
    if length > 0xffffffff:
        length = 0xffffffff  # Unknown movie duration.
    mvhd = full(b'mvhd', words(0, 0, clock, length, 65536, 1 << 24) + bytes(8)
                + MATRIX + bytes(24) + words(8))
    tkhd = full(b'tkhd', words(0, 0, 7, 0, length) + bytes(12) + words(1 << 24)
                + MATRIX + bytes(8), 7)
    mdhd = full(b'mdhd', words(0, 0, scale, duration, 0x55c40000))
    hdlr = full(b'hdlr', words(0) + b'soun' + bytes(13))
    ref = full(b'url ', b'other.mp4\0' if external else b'', 0 if external else 1)
    info = full(b'smhd', words(0)) + box(b'dinf', full(b'dref', words(1) + ref))
    audio = pack('>6xH8xHH4xI', 1, 2, 16, 48000 << 16)
    entry = pack('>6xH8xHH4xI', 1, channels, 16, 48000 << 16)
    table = full(b'stsd', words(1) + box(codec, entry + boxes))
    sizes = list(map(len, frames))
    data = box(b'mdat', b''.join(frames))
    empty = full(b'stts', words(0)) + full(b'stsc', words(0))
    empty += full(b'stsz', words(0, 0)) + full(b'stco', words(0))
    mvex = b''
    if start is None:
        n = len(frames)
        pos = len(FTYP) + 8
        table += full(b'stts', words(n) + b''.join(words(1, d) for d in deltas))
        table += full(b'stsc', words(1, 1, n, 1))
        if compact:
            table += full(b'stz2', words(8, n) + bytes(sizes))
        else:
            table += full(b'stsz', words(0, n, *sizes))
        table += full(b'co64', pack('>IQ', 1, pos + offset_delta))
        if not all(sync):
            table += full(b'stss', words(sum(sync), *(i for i, key in enumerate(sync, 1) if key)))
    else:
        table += empty
        mvex = box(b'mvex', full(b'trex', words(1, 1, 1, 4, 0)) + full(b'trex', words(7, 1, 0, 0, 0)))
    minf = box(b'minf', info + box(b'stbl', table))
    mapping = b''
    if edits:
        fmt = '>QqI' if edit_version else '>IiI'
        rows = b''.join(pack(fmt, d, t, 65536) for d, t in edits)
        mapping = box(b'edts', full(b'elst', words(len(edits)) + rows, edit_version << 24))
    track = box(b'trak', tkhd + mapping + box(b'mdia', mdhd + hdlr + minf))
    pcm = full(b'stsd', words(1) + box(b'ipcm', audio + full(b'pcmC', b'\x01\x10')))
    pcm_header = full(b'tkhd', words(0, 0, 1, 0, 0) + bytes(16) + MATRIX + bytes(8))
    pcm_media = full(b'mdhd', words(0, 0, 48000, 0, 0x55c40000)) + hdlr
    other = box(b'trak', pcm_header + box(b'mdia', pcm_media + box(b'minf', info + box(b'stbl', pcm + empty))))
    moov = box(b'moov', mvhd + other + track + mvex)
    if start is None:
        return FTYP + data + moov, pos

    def moof(offset):
        frag = full(b'tfhd', words(7), 0x20000) + full(b'tfdt', pack('>Q', start), 1 << 24)
        run = words(len(frames), offset)
        for delta, size, key in zip(deltas, sizes, sync):
            run += words(delta, size, 0 if key else 0x10000)
        return box(b'moof', full(b'mfhd', words(1)) + box(b'traf', frag + full(b'trun', run, 0x701)))

    offset = len(moof(0)) + 8
    return FTYP + moov + moof(offset + offset_delta) + data, len(FTYP) + len(moov) + offset


def streams_command(tool):
    """Build-tree ooa_streams or the installed ooa streams command."""
    return tool if isinstance(tool, list) else [tool]


class MovieTest(unittest.TestCase):
    def inspect(self, data, *, stream=1, fmt=None, reject=False):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / 'audio'
            path.write_bytes(data)
            args = [*streams_command(self.tool), 'inspect', fmt or self.format_name, path]
            if stream is not None:
                args += ['--coded-stream', str(stream)]
            result = subprocess.run(args, capture_output=True)
        self.assertEqual(result.returncode, int(reject), (fmt, stream, result.stderr))
        if reject:
            return result.stderr.decode()
        return list(map(json.loads, result.stdout.splitlines()))
