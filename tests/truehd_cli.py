# SPDX-License-Identifier: Apache-2.0
"""TrueHD file CLI: selected programme, inspect clock and paired WAVE/JSONL exports."""
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

from cli_tests import matroska_tracks, mkv_audio, wav_payload
from truehd_containers import access_units, matroska, mp4, segmented_track, edit_list
from truehd_matrix import rate_vector
from truehd_eight import surround
from truehd_fourth import THREE, evolution, fourth
from truehd_render import FRAME_BYTES_51, RenderCase, points, timeline


class TruehdCliTests(RenderCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        self.root = Path(work.name)
        self.wav = self.root / 'out.wav'
        self.sidecar = self.root / 'out.wav.jsonl'
        self.raw = timeline()
        self.units = access_units(self.raw)

    def source(self, name, data):
        path = self.root / name
        path.write_bytes(data)
        return path

    def invoke(self, command, source, *options, error=False):
        args = [self.cli, command, source, *options]
        export = command in ('render', 'decode')
        if export:
            args.extend(['--output', self.wav])
        if error:
            before = {p: p.read_bytes() for p in self.root.iterdir()}
        call = subprocess.run(args, capture_output=True, text=True)
        if error:
            self.assertEqual(call.returncode, 1, call.stderr)
            self.assertEqual({p: p.read_bytes() for p in self.root.iterdir()}, before)
            return
        self.assertEqual(call.returncode, 0, call.stderr)
        text = self.sidecar.read_text(encoding='utf-8') if export else call.stdout
        return [json.loads(line) for line in text.splitlines()]

    def check_wave(self, rows, channels, expected, expected_rate=48000):
        data = self.wav.read_bytes()
        fmt = data.index(b'fmt ') + 8
        tag, count, rate, _, stride, bits = struct.unpack_from('<HHIIHH', data, fmt)
        mask = 0
        if tag == 0xfffe:
            mask, tag = struct.unpack_from('<II', data, fmt + 20)
        self.assertEqual((tag, count, rate, stride, bits), (3, channels, expected_rate, 4 * channels, 32))
        if channels in (3, 8):
            # Source slots and OOA's side-before-rear 7.1 order have no WAVE mask.
            self.assertEqual(mask, 0)
        segment, = [row for row in rows if row['type'] == 'segment']
        self.assertEqual((segment['channels'], segment['rate'], segment['wave_mask']), (count, rate, mask))
        self.assertEqual(wav_payload(self.wav), expected)
        self.assertEqual((rows[-1]['type'], rows[-1]['exported_samples']), ('end', len(expected) // stride))

    def test_native_rate_wave(self):
        for code, rate in ((0, 48000), (8, 44100), (1, 96000), (9, 88200), (2, 192000), (10, 176400)):
            size = 40 << (code & 7)
            data, samples = rate_vector(code, size)
            src = self.source('music.thd', data)
            with self.subTest(rate=rate):
                track, = self.invoke('tracks', src)
                self.assertTrue(track['codec_supported'])
                self.assertEqual(track['sample_rate'], rate)
                rows = self.invoke('inspect', src)
                self.assertEqual([(r['frames'], r['output_sample']) for r in rows if r['type'] == 'frame'],
                                 [(size, 0), (1, size)])
                pcm = b''.join(struct.pack('<6f', *(v / 2**23 for v in row)) for row in samples)
                rows = self.invoke('decode', src, '--base', '--overwrite')
                self.check_wave(rows, 6, pcm, rate)

    def test_edit_list_and_explicit_segment(self):
        movie = self.source('cuts.mp4', mp4((self.units, 48000, None, 84),
                                             elst=edit_list((0, 13), (92, 63), (345, 8))))
        pcm = self.render(self.raw)
        rows = self.invoke('render', movie, '--target', '5.1')
        stride = FRAME_BYTES_51
        self.check_wave(rows, 6, pcm[:13*stride] + pcm[92*stride:155*stride] + pcm[345*stride:])
        data, second = segmented_track(self.units)
        mkv = self.source('two.mkv', data)
        rows = self.invoke('inspect', mkv, '--segment', '1')
        self.assertEqual((rows[0]['segment'], rows[0]['segment_pts'], rows[0]['time_base']),
                         (1, 171, [1, 1000]))
        self.assertEqual((rows[2]['output_sample'], rows[2]['source_byte_offset']), (0, 0))
        pcm = self.render(second)
        rows = self.invoke('render', mkv, '--target', '5.1', '--segment', '1', '--overwrite')
        self.check_wave(rows, 6, pcm[48*stride:304*stride] + pcm[400*stride:])
        self.invoke('decode', mkv, '--segment', '2', '--scene', '--overwrite', error=True)

    def test_leading_empty_edit(self):
        # Media sample 72 follows 109 frames of silence on the 44.1 kHz movie clock.
        movie = self.source('delayed.mp4', mp4((self.units, 90000, None, 350), movie_clock=44100,
                                               elst=edit_list((-1, 100), (135, 250))))
        pcm = self.render(self.raw)
        stride = FRAME_BYTES_51
        rows = self.invoke('render', movie, '--target', '5.1')
        self.check_wave(rows, 6, bytes(109 * stride) + pcm[72*stride:344*stride])
        segment, = [row for row in rows if row['type'] == 'segment']
        self.assertEqual(segment['leading_silence'], 109)
        signals = b''.join(struct.pack('<3f', 64/512, -96/512, (32 + i//40)/512) for i in range(72, 344))
        rows = self.invoke('decode', movie, '--scene', '--overwrite')
        self.check_wave(rows, 3, bytes(109 * 12) + signals)
        plain = self.source('plain.mp4', mp4((self.units, 48000, None, 360)))
        rows = self.invoke('render', plain, '--target', '5.1', '--overwrite')
        self.check_wave(rows, 6, pcm)
        segment, = [row for row in rows if row['type'] == 'segment']
        self.assertEqual(segment['leading_silence'], 0)

    def test_inspect_timeline(self):
        eac3 = Path(__file__).with_name('c_api_room.ec3').read_bytes()
        tracks = [mkv_audio(), mkv_audio(b'A_TRUEHD', channels=8)]
        source = self.source('mixed.mkv', matroska_tracks(tracks, [(1, 0, eac3, 0), (2, 0, self.raw, 0)]))
        tracks = self.invoke('tracks', source)
        self.assertEqual([(r['stream'], r['codec'], r['codec_supported']) for r in tracks],
                         [(0, 'eac3', True), (1, 'truehd', True)])
        self.invoke('inspect', source, error=True)
        programmes = self.invoke('programmes', source, '--stream', '1')
        self.assertEqual([(p['presentation'], p['substream_mask']) for p in programmes],
                         [(0, 1), (1, 2), (2, 4), (3, 8)])
        rows = self.invoke('inspect', source, '--stream', '1')
        self.assertEqual(rows[0]['stream'], 1)
        frames = [r for r in rows if r['type'] == 'frame']
        self.assertEqual((rows[-1]['type'], rows[-1]['frames'], len(frames)), ('end', 9, 9))
        offset = 0
        for i, (row, unit) in enumerate(zip(frames, self.units)):
            self.assertEqual((row['output_sample'], row['source_byte_offset']), (65520 + 40 * i, offset))
            self.assertEqual((row['frames'], row['channels'], row['presentation'], row['substream_mask']),
                             (33 if i == 8 else 40, 3, 3, 8))
            self.assertEqual(row['oamd_bytes'], {0: 11, 2: 10}.get(i, 0))
            self.assertEqual(row['sample_offset'], 7 if i in (0, 2) else None)
            offset += len(unit)

    def test_decode_selected_track(self):
        audio = mkv_audio(b'A_TRUEHD', channels=8)
        blocks = [(1, 0, surround(), 0), (2, 0, self.units[:6], -2_000_000, 'ebml', 5),
                  (2, 5, b''.join(self.units[6:]), 0)]
        source = self.source('tracks.mkv', matroska_tracks([audio, audio], blocks))
        self.invoke('decode', source, '--scene', '--stream', '2', error=True)
        rows = self.invoke('decode', source, '--scene', '--stream', '1')
        signals = b''.join(struct.pack('<3f', 64/512, -96/512, (32 + i//40)/512) for i in range(96, 353))
        self.check_wave(rows, 3, signals)
        rows = self.invoke('decode', source, '--base', '--stream', '0', '--overwrite')
        self.check_wave(rows, 8, struct.pack('<8f', *(i / 2**23 for i in range(10, 81, 10))) * 40)

    def test_render_and_publish(self):
        raw = self.source('input.thd', self.raw)
        edited = self.source('edit.mp4', mp4((self.units, 90000, 72, 264)))
        broken = self.source('short.thd', self.raw[:-1])
        options = ('--target', '5.1')
        reference = self.render(self.raw)
        self.invoke('render', broken, *options, error=True)
        self.check_wave(self.invoke('render', raw, *options), 6, reference)
        self.invoke('render', edited, *options, error=True)
        self.invoke('render', broken, *options, '--overwrite', error=True)
        rows = self.invoke('render', edited, *options, '--overwrite')
        self.check_wave(rows, 6, reference[72*FRAME_BYTES_51:336*FRAME_BYTES_51])

    def test_assume_au_offset(self):
        extra = evolution(points('L', snap=True), None)
        unit = fourth(THREE, 0, values=(64, -96, 32), steps=(14,) * 3, extra=extra)
        raw = self.source('untimed.thd', unit)
        self.invoke('render', raw, '--target', '5.1', error=True)
        rows = self.invoke('render', raw, '--target', '5.1', '--assume-au-offset')
        self.assertTrue(rows[0]['assume_au_offset'])
        self.check_wave(rows, 6, struct.pack('<6f', -96/512, 0, 0, 0, 0, 0) * 40)

    @unittest.skipUnless('--binaural' in sys.argv, 'needs the scene binaural backend')
    def test_binaural_discard_padding(self):
        data = matroska((0, self.units[:6], 2_000_000, 'xiph', 5), (5, b''.join(self.units[6:]), 0))
        rows = self.invoke('render', self.source('gap.mkv', data), '--target', 'binaural')
        self.assertEqual((rows[0]['native_profile'], rows[0]['binaural_filters']), (1, 'oar-ambient'))
        reference = self.render(self.raw, 'binaural')
        self.check_wave(rows, 2, reference[:144*8] + reference[240*8:])
        rows = self.invoke('render', self.root / 'gap.mkv', '--target', 'binaural', '--overwrite',
                           '--binaural-filters', 'oar-direct', '--native-profile', 'ooa-room-v1')
        self.assertEqual((rows[0]['native_profile'], rows[0]['binaural_filters']), (2, 'oar-direct'))


if __name__ == '__main__':
    TruehdCliTests.cli = sys.argv.pop(1)
    TruehdCliTests.exe = sys.argv.pop(1)
    if '--binaural' in sys.argv:
        sys.argv.remove('--binaural')
    unittest.main()
