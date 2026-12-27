# SPDX-License-Identifier: Apache-2.0
"""Static A-JOC downmix in a version 2 AC-4 frame. TS 103 190-2 §§6.2.1–6.2.9."""
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

from ac4_mp4 import bits, dsi_v1, movie, variable_bits
import ac4_objects_cli as direct
from ac4_rate_cli import LENGTHS, TICKS
import ac4_surround_cli as surround
from ac4_surround_cli import check_pcm
from coded_mp4_fixture import streams_command


def transform_length(index):
    return 2048 if index == 13 else LENGTHS[index]


def core_element(mode, config, index, cross=False):
    # Reuse the five spectral bases and known matrices of the Part 1
    # fixture. Count their bits before byte_align: ajoc() starts immediately
    # after the last SNF flag. Configurations 0 and 2 append a separate C.
    data = surround.coded_audio(mode, config, index, cross=cross)
    n = transform_length(index)
    info = 7 if n >= 1536 else 8
    pulse = 22 if n <= 512 else 24  # two bands, one four-tuple is zero
    size = 5 + (pulse * 5) + (4*info + 7, 2*info + 16, 2*info + 14, info + 26)[config]
    if mode == 4:
        size += (3 if n >= 1536 else 2) + pulse - 1
    pad = 8*len(data) - size
    assert 0 <= pad < 8 and not int.from_bytes(data, 'big') % (1 << pad)
    return [(int.from_bytes(data, 'big') >> pad, size)]


def dry_matrix(objects):
    # Sparse 1-band upmix. The first five rows select L,R,C,Ls,Rs.
    # Subsequent rows each mix two inputs of opposite sign. Coarse
    # F0 indices 30 and 20 give +1025/1024 and -1025/1024.
    fields = [(0, 3), ((1 << objects) - 1, objects), (1, 2), (0, 11)]
    words = [(1, 1)]  # no time differences for point 0
    for i in range(objects):
        a = i % 5
        b = (a + i // 5) % 5 if i >= 5 else None
        fields += [(31, 5)]  # nb=1, coarse, sparse
        for ch in range(5):
            fields += [(int(ch in (a, b)), 1)]
            if ch == a:
                words += [(15, 4)]
            elif ch == b:
                words += [(0x159, 9)]
    return fields + words


def updates(objects, independent, sample_offset=0, lfe=False):
    # One block at an explicit sample, then object-major dynamic data.
    fields = [(1, 1), (3, 2), (sample_offset % 32, 5), (1, 3), (sample_offset // 32, 6), (0, 2)]
    if lfe:
        fields += [(0b010, 3)]  # LFE has basic properties only
    for i in range(objects):
        if independent:
            fields += [(0b01, 2), (3*i, 6), (31, 6), (0, 5), (3, 2), (0, 1)]
        else:
            fields += [(0b0110, 4)]  # Active, reuse basic and render information
    return fields


def frame(mode, seq, config=0, *, index=13, rate=48000, independent=True, objects=6,
          adaptive=False, dmx_count=5, dmx_assignment=((1, 1),), dialnorm=96, compat=1, cross=False,
          sample_offset=0, update_fields=None, matrix=None, dialogue=((0, 2),), presentation=None,
          metadata=None, audio=None, assignment=((1, 1),), common=((1, 1), (0, 2))):
    lfe = mode == 4
    if audio is None:
        if matrix is None:
            matrix = dry_matrix(objects)
        if update_fields is None:
            update_fields = updates(objects, independent, sample_offset, lfe)
        audio = bits(core_element(mode, config, index, cross) + matrix + list(dialogue) + update_fields)
    if metadata is None:
        metadata = bits([(0, 4), (1, 7), (0, 3)])
    if presentation is None:
        # Includes b_stereo_dmx_coeff plus both core correction flags.
        presentation = bits([(0, 1), (dialnorm, 7), (0, 1), (1, 5), (0, 7)])
    payload = struct.pack('>H', len(audio) << 1) + audio + metadata
    sync = (int(independent), 1)
    fs = int(rate == 48000)
    toc = [(2, 2), (seq, 10), (0, 1), (fs, 1), (index, 4), sync, (1, 1), (0, 2)]
    toc += [(1, 1), (2, 2), (compat, 3), (0, 1)]
    if index <= 4 or 7 <= index <= 9:
        toc += [(0, 1)]
    if 5 <= index <= 12:
        toc += [(0, 1)]
    toc += [(0, 10), (0, 1), (0, 3), (0, 3), sync, (0, 2)]
    # One audio substream, no external OAMD, A-JOC.
    toc += [(0b101001, 6), (int(lfe), 1), (int(not adaptive), 1)]
    if adaptive:
        toc += [(dmx_count - 1, 4)] + list(dmx_assignment)
    toc += [(0, 1)] if common is None else [(1, 1)] + list(common)
    toc += [(min(objects-1, 15), 4)]
    if objects >= 16:
        toc += variable_bits(objects - 16, 3)
    toc += list(assignment) + [(0, fs + 1), sync, (1, 2), (0, 1)]
    raw = bits(toc + [(2, 2), (len(presentation), 11), (len(payload), 11)]) + presentation + payload
    return b'\xac\x40' + struct.pack('>H', len(raw)) + raw


def program(mode, index=13, rate=48000, *, objects=6, compat=1, offsets=None, counters=range(5)):
    if offsets is None:
        offsets = (0,) * 5
    return [frame(mode, counters[i], config, index=index, rate=rate, objects=objects, compat=compat,
                  independent=i % 2 == 0, cross=i == 1, sample_offset=offsets[i])
            for i, config in enumerate((0, 0, 1, 2, 3))]


def mp4(packets, mode=3, start=None, *, objects=6, compat=1, edits=None, index=13, adaptive_inputs=None,
        object_flags=4):
    # Annex E.10–11. The core and A-JOC group independently describe
    # the downmix. Both object counts exclude a separately coded LFE.
    core = [(3, 2), (mode-3, 2)] if adaptive_inputs is None else [(2, 2)]
    group = [(3, 2)] if adaptive_inputs is None else [(2, 2), (adaptive_inputs-1, 4)]
    body = bits([(31, 5), (compat, 3), (0, 21)] + core + [(0, 1), (4, 3), (1, 8), (0, 3)]
                + group + [(objects-1, 6), (object_flags, 4), (0, 5)])
    dsi = dsi_v1(index, presentations=[bytes([1, len(body)]) + body])
    # Part 1 Table E.1. The media clock represents each AU exactly.
    # Movie edit durations use 48 kHz, media offsets use the track clock.
    ticks = 5 * 2048 if index == 13 else TICKS[index]
    scale, duration = (240000, ticks) if ticks % 5 else (48000, ticks // 5)
    if edits is None:
        edits = [(ticks // 5 + 87, (start or 0) + duration - 33 * (scale // 48000))]
    data, _ = movie([p[4:] for p in packets], [duration]*len(packets), scale=scale, movie_scale=48000, dsi=dsi,
                    start=start, edits=edits, edit_version=int(start is not None),
                    sync=[bool(p[6] & 0x20) for p in packets])
    return data


class AjocFile(unittest.TestCase):
    kind = 'ac4-ajoc-core'

    def run_file(self, data, *args, reject=False, kind=None):
        with tempfile.TemporaryDirectory() as directory:
            source, output = Path(directory) / 'input', Path(directory) / 'audio.f32le'
            source.write_bytes(data)
            result = subprocess.run([*streams_command(self.tool), 'decode', kind or self.kind, source, output, *args],
                                    capture_output=True)
            if reject:
                self.assertEqual(result.returncode, 1, result.stderr)
                self.assertFalse(output.exists())
                self.assertFalse(result.stdout)
                return
            self.assertEqual(result.returncode, 0, result.stderr)
            return json.loads(result.stdout), output.read_bytes()

    def check_movie(self, packets, mode, channels, expected):
        for start in (None, 2**35):
            data = mp4(packets, mode, start)
            args = ('--coded-stream', '1')
            self.assertEqual(self.run_file(data, *args), expected)
            self.assertEqual(self.run_file(data, *args, '--timeline', 'movie')[1],
                             expected[1][2015*channels*4:4150*channels*4])


class Core(AjocFile):
    def test_static_bed(self):
        for mode, index, rate in ((3, 13, 48000), (4, 13, 48000), (4, 13, 44100),
                                  (3, 3, 48000), (4, 12, 48000)):
            with self.subTest(mode=mode, index=index, rate=rate):
                packets = program(mode, index, rate)
                raw = b''.join(packets)
                report, pcm = self.run_file(raw)
                speakers = surround.SPEAKERS[mode]
                self.assertEqual((report['profile'], report['speakers'], report['channels']),
                                 ('ac4_ajoc_core_asf', list(speakers), len(speakers)))
                self.assertEqual((report['ajoc_downmix_count'], report['object_count']), (mode+2, mode+3))
                self.assertNotIn('objects', report)
                self.assertEqual((report['access_units'], report['sample_rate']), (5, rate))
                check_pcm(self, mode, index, struct.unpack(f'<{len(pcm)//4}f', pcm))
                self.assertEqual(self.run_file(raw * 2)[1], pcm * 2)
                if index == 13 and rate == 48000:
                    self.assertEqual(self.run_file(raw, '--preroll', '2')[1], pcm[4096*len(speakers)*4:])
                    self.check_movie(packets, mode, len(speakers), (report, pcm))

    def test_core_presentation_fields(self):
        # Custom stereo mix with LtRt and LFE, object and core corrections.
        extra = [(1, 1), (5, 6), (1, 1), (42, 6), (1, 1), (16, 5), (0, 2)]
        extra += [(3, 2)] + [(1, 1), (12, 5)] * 9 + [(1, 1), (12, 10), (1, 1), (14, 5)]
        pres = bits([(0, 1), (88, 7), (0, 1), (1, 5), (0, 3)] + extra)
        report, pcm = self.run_file(frame(4, 0, presentation=pres))
        self.assertEqual(report['input_dialnorm_dbfs'], {'min': -22, 'max': -22})
        self.assertEqual(pcm, self.run_file(frame(4, 0))[1])
        self.run_file(frame(4, 0, presentation=pres[:-1]), reject=True)
        self.run_file(frame(4, 0, presentation=pres + b'\x12'), reject=True)

    def test_profile_and_bounds(self):
        for bad in (surround.frame(3, 0), direct.frame(5, 0), frame(3, 0, adaptive=True),
                    frame(3, 0, compat=0), frame(3, 0, objects=16), frame(3, 0, compat=3, objects=18),
                    frame(3, 0, audio=surround.coded_audio(3, 0)), frame(4, 0, metadata=b''),
                    frame(3, 0, matrix=[(0, 9), (3, 2)]), frame(3, 0) + frame(4, 1),
                    frame(3, 0, independent=False), frame(3, 0) + frame(3, 1, objects=7)):
            self.run_file(bad, reject=True)
        for other in ('ac4-asf', 'ac4-objects'):
            self.run_file(frame(3, 0), kind=other, reject=True)
        # A-JOC control data outside the core-only contract can be
        # skipped even with a large upmix and a distinct LFE.
        report, _ = self.run_file(frame(4, 0, objects=17, compat=3))
        self.assertEqual((report['object_count'], report['channels']), (18, 6))


if __name__ == '__main__':
    AjocFile.tool = sys.argv[1]
    unittest.main(argv=sys.argv[:1])
