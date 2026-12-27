# SPDX-License-Identifier: Apache-2.0
"""TrueHD file CLI: selected programme, inspect clock and paired WAVE/JSONL exports."""
import json
from pathlib import Path
import signal
import struct
import subprocess
import sys
import tempfile
import unittest

from cli_tests import matroska_tracks, mkv_audio, wav_payload, wave_with_fact
from truehd_containers import (access_units, audible, clock, cut, edit_list, fourth_96k_cases,
                               interleave_ac3, matroska, mp4, segmented_track)
from truehd_fragmented import COVERED_RUNS, covered_movie96, fragment, initialization
from truehd_matrix import rate_vector, six_channel
from truehd_eight import independent_bed, pcm as encode_pcm24, surround
from truehd_fourth import THREE, evolution, fourth, minor
from truehd_native_rate import motion96
from truehd_probe import MIXED, SMPTE_TIMESTAMP
from truehd_render import FRAME_BYTES_51, RAMP_64, RenderCase, points, timeline
from truehd_render_clock import levels, stream
from truehd_render_isf import EXPANDED, mixed_stimulus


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

    def check_wave(self, rows, channels, expected, expected_rate=48000, *, expected_mask=None):
        data = self.wav.read_bytes()
        fmt = data.index(b'fmt ') + 8
        tag, count, rate, _, stride, bits = struct.unpack_from('<HHIIHH', data, fmt)
        mask = 0
        if tag == 0xfffe:
            mask, tag = struct.unpack_from('<II', data, fmt + 20)
        self.assertEqual((tag, count, rate, stride, bits), (3, channels, expected_rate, 4 * channels, 32))
        if expected_mask is not None:
            self.assertEqual(mask, expected_mask)
        elif channels in (3, 8):
            # Source slots and OOA's side-before-rear 7.1 order have no WAVE mask.
            self.assertEqual(mask, 0)
        segment, = [row for row in rows if row['type'] == 'segment']
        self.assertEqual((segment['channels'], segment['rate'], segment['wave_mask']), (count, rate, mask))
        self.assertEqual(wav_payload(self.wav), expected)
        self.assertEqual((rows[-1]['type'], rows[-1]['exported_samples']), ('end', len(expected) // stride))

    def test_ac3_interleaved_offsets(self):
        raw, _ = covered_movie96('pcm')
        paired = interleave_ac3(raw)
        path = self.source('pair.thd+ac3', paired)
        rows = self.invoke('inspect', path)
        self.assertEqual((rows[0]['codec'], rows[0]['presentation'], rows[0]['interleaved_ac3']),
                         ('truehd', 3, True))
        frames = [r for r in rows if r['type'] == 'frame']
        self.assertEqual([r['output_sample'] for r in frames], [65521 + i * 80 for i in range(40)])
        self.assertEqual((rows[-1]['companion_frames'], rows[-1]['companion_bytes']), (2, len(paired) - len(raw)))
        for frame, au in zip(frames, access_units(raw)):
            for offset, data in ((frame['source_byte_offset'], raw), (frame['file_position'], paired)):
                self.assertEqual(data[offset:offset + len(au)], au)
        rows = self.invoke('render', path, '--target', '5.1', '--evolution-clock', 'pcm')
        self.check_wave(rows, 6, self.render(raw, '5.1', '--evolution-clock', 'pcm'), 96000)

    def test_six_channel_wave_roles(self):
        names = ('front_left', 'front_right', 'centre', 'lfe', 'surround_left', 'surround_right',
                 'top_front_left', 'top_front_right', 'back_centre')
        # FL FR FC LFE SL SR TFL TFR BC use WAVE bits 0, 1, 2, 3, 9, 10, 12, 14 and 8.
        for groups, mask, row in [(3, 0x007, (1, 2, 3)), (5, 0x00b, (1, 2, 4)),
                                  (7, 0x00f, (1, 2, 3, 4)), (9, 0x603, (1, 2, 5, 6)),
                                  (11, 0x607, (1, 2, 3, 5, 6)), (13, 0x60b, (1, 2, 4, 5, 6)),
                                  (15, 0x60f, (1, 2, 3, 4, 5, 6)), (23, 0x500f, (1, 2, 3, 4, 7, 8)),
                                  (25, 0x5603, (1, 2, 5, 6, 7, 8)),
                                  (0x83, 0x107, (1, 2, 3, 9)), (0x87, 0x10f, (1, 2, 3, 4, 9))]:
            with self.subTest(groups=groups):
                src = self.source('bed.thd', six_channel(groups & 31, row, copy_groups=groups))
                rows = self.invoke('decode', src, '--base', '--overwrite')
                pcm = struct.pack(f'<{len(row)}f', *(v / 2**23 for v in row)) * 40
                self.check_wave(rows, len(row), pcm, expected_mask=mask)
                self.assertEqual([s['name'] for s in rows[1]['channel_order']], [names[v - 1] for v in row])

    def test_eight_channel_wave_roles(self):
        # WAVE retains the original group order even when a native mask
        # would put BC, BL/BR or FLC/FRC before SL/SR.
        for groups, top_side, mask, roles in [
            (0x4b, False, 0, 'centre side_left side_right rear_left rear_right'),
            (0x8f, False, 0, 'centre lfe surround_left surround_right back_centre'),
            (0x2f, False, 0, 'centre lfe surround_left surround_right front_left_of_centre front_right_of_centre'),
            (0x1b, True, 0, 'centre surround_left surround_right top_side_left top_side_right'),
            (0x100f, False, 0, 'centre lfe surround_left surround_right lfe2'),
            (0x1a1, False, 0x9c3, 'front_left_of_centre front_right_of_centre back_centre top_centre'),
            (0x80f, False, 0x260f, 'centre lfe surround_left surround_right top_front_centre'),
        ]:
            with self.subTest(groups=hex(groups)):
                names = ['front_left', 'front_right', *roles.split()]
                count = len(names)
                row = range(1, count + 1)
                src = self.source('bed.thd', independent_bed(groups, row, top_side))
                rows = self.invoke('decode', src, '--base', '--overwrite')
                self.check_wave(rows, count, struct.pack(f'<{count}f', *(v / 2**23 for v in row)) * 40,
                                expected_mask=mask)
                self.assertEqual([s['name'] for s in rows[1]['channel_order']], names)

    def test_height_wave_roles(self):
        # WAVE has TFL/TFR bits but no top-side pair in its 32-bit mask.
        pcm = struct.pack('<8f', *(i / 2**23 for i in range(10, 81, 10))) * 40
        for top_side, mask in [(False, 0x560f), (True, 0)]:
            with self.subTest(top_side=top_side):
                src = self.source('height.thd', surround(assignment=0x1f, top_side=top_side))
                rows = self.invoke('decode', src, '--base', '--overwrite')
                self.check_wave(rows, 8, pcm, expected_mask=mask)

    def test_fourteen_channel_wave_roles(self):
        # Two rooms share the same PCM stride but have different intermediate pairs.
        for target, left, pair, offset in [('7.1.6', 'Tsl', 'top_side', 10), ('9.1.4', 'Lw', 'wide', 8)]:
            with self.subTest(target=target):
                metadata = evolution(points(left, 'Tbr', snap=True), 0)
                data = fourth(THREE, 0, values=(64, 96, -32), steps=(14, 14, 14), extra=metadata)
                rows = self.invoke('render', self.source('points.thd', data), '--target', target, '--overwrite')
                pcm = [0.] * 14
                pcm[offset], pcm[-1] = 96 / 512, -32 / 512
                self.check_wave(rows, 14, struct.pack('<14f', *pcm) * 40, expected_mask=0)
                segment, = [row for row in rows if row['type'] == 'segment']
                order = [entry['name'] for entry in segment['channel_order']]
                self.assertEqual(order[offset:offset+2], [pair + '_left', pair + '_right'])
                self.assertEqual(order[-1], 'top_rear_right')

    def test_smpte_mixed_programme(self):
        data, _ = mixed_stimulus()
        raw = self.source('mixed.thd', data)
        stamped = self.source('stamped.mlp', SMPTE_TIMESTAMP + data)
        for command in ('tracks', 'programmes', 'inspect'):
            with self.subTest(command=command):
                self.assertEqual(self.invoke(command, stamped), self.invoke(command, raw))
        # The elementary byte clock, OAMD updates and all 14 signal columns
        # remain aligned through the second major sync and its permutation.
        rows = self.invoke('decode', raw, '--scene')
        pcm = wav_payload(self.wav)
        self.assertEqual(self.invoke('decode', stamped, '--scene', '--overwrite'), rows)
        self.assertEqual(wav_payload(self.wav), pcm)
        if self.has_isf:
            rendered = self.invoke('render', stamped, '--target', '7.1.4', '--overwrite')
            self.check_wave(rendered, 12, self.render(data, '7.1.4'))

    def test_overlap_profile(self):
        # The profile and the optional coefficient bundle are separate capabilities.
        data, _ = mixed_stimulus()
        src = self.source('rings.thd', data)
        profile = 'ooa-isf-overlap-v1'
        for target in EXPANDED:
            with self.subTest(target=target):
                args = ('--target', target, '--native-profile', profile, '--overwrite')
                if not self.has_isf:
                    self.invoke('render', src, *args, error=True)
                    continue
                rows = self.invoke('render', src, *args)
                self.assertEqual(rows[0]['native_profile'], 5)
                raw = self.render(data, target, '--profile', profile)
                self.check_wave(rows, 16 if target == '9.1.6' else 14, raw, expected_mask=0)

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

    def test_fourth_rate_selection(self):
        # Both rates have 80 frames per AU. Only 96 kHz supports
        # presentation 3. The eight-channel compatibility bed works at both.
        for code, rate in ((1, 96000), (9, 88200)):
            with self.subTest(rate=rate):
                src = self.source('four.thd', fourth(rate=code))
                inspected = self.invoke('inspect', src)
                self.assertEqual(inspected[0]['presentation'], 3 if rate == 96000 else 2)
                base = self.invoke('decode', src, '--base', '--overwrite')
                bed = struct.pack('<8f', *(n / 2**23 for n in range(1, 9))) * 80
                self.check_wave(base, 8, bed, rate)
                if rate == 88200:
                    self.invoke('decode', src, '--scene', '--overwrite', error=True)
                    continue
                slots = self.invoke('decode', src, '--scene', '--overwrite')
                signals = struct.pack('<12f', *(n / 2**23 for n in range(1, 13))) * 80
                self.check_wave(slots, 12, signals, rate, expected_mask=0)

    def test_fourth_96k(self):
        # Inspection follows original AUs. Export follows edits, codec
        # padding and the 96 kHz media clock, including replayed samples.
        for name, data, samples, clock_rate in fourth_96k_cases():
            with self.subTest(container=name):
                src = self.source(name, data)
                track, = self.invoke('tracks', src)
                self.assertEqual((track['codec_supported'], track['sample_rate']), (True, 96000))
                head, segment, *frames, end = self.invoke('inspect', src)
                self.assertEqual((head['presentation'], head['sample_rate'], end['frames']), (3, 96000, 3))
                self.assertEqual([(r['output_sample'], r['frames'], r['substream_mask']) for r in frames],
                                 [(0, 80, 8), (80, 80, 8), (160, 63, 8)])
                self.assertEqual([(r['oamd_bytes'], r['sample_offset']) for r in frames],
                                 [(len(points('L', lfe=True)), 63), (0, None), (0, None)])
                if clock_rate:
                    self.assertEqual(head['time_base'], [1, clock_rate])
                    self.assertEqual([r['packet_pts'] for r in frames],
                                     [0, 75, 150] if clock_rate == 90000 else [125, None, None])
                rows = self.invoke('decode', src, '--scene', '--overwrite')
                self.assertEqual(rows[0]['presentation'], 3)
                self.assertEqual(rows[1]['channel_order'], segment['channel_order'])
                self.assertEqual([(s['kind'], s['bed_role'], s['dynamic_ordinal']) for s in segment['channel_order']],
                                 [(2, 3, 0), (4, 0, 0), (4, 0, 1)])
                pcm = b''.join(struct.pack('<3f', *(x / 2**23 for x in row)) for row in samples)
                self.check_wave(rows, 3, pcm, 96000)
                self.assertEqual(rows[-1]['exported_edit_silence'], 6 if clock_rate == 90000 else 0)
                self.invoke('render', src, '--target', '5.1', '--overwrite', error=True)

    def test_speakers_96k(self):
        # Unit-gain snaps put the two objects at +45 and -45 degrees.
        # The custom target swaps them and puts LFE between them.
        extra = evolution(points('L', 'R', lfe=True, snap=True), 0)
        speakers = [{'id': 19, 'azimuth': -45, 'elevation': 0}, {'role': 'LFE'},
                    {'id': 7, 'azimuth': 45, 'elevation': 0}]
        layout = self.source('room.json', json.dumps({'speakers': speakers}).encode())
        for name, data, samples, clock_rate in fourth_96k_cases(extra=extra):
            with self.subTest(container=name):
                src = self.source(name, data)
                rows = self.invoke('render', src, '--target', '5.1', '--overwrite')
                self.assertEqual((rows[0]['sample_rate'], rows[0]['presentation'], rows[1]['delay_samples']),
                                 (96000, 3, 0))
                self.assertEqual(rows[-1]['exported_edit_silence'], 6 if clock_rate == 90000 else 0)
                pcm = b''.join(struct.pack('<6f', left/2**23, right/2**23, 0, lfe/2**23, 0, 0)
                               for lfe, left, right in samples)
                self.check_wave(rows, 6, pcm, 96000)
                rows = self.invoke('render', src, '--layout-file', layout, '--overwrite')
                self.assertEqual(rows[0]['native_profile'], 6)
                self.assertEqual([s['custom_id'] for s in rows[1]['channel_order']], [19, 0, 7])
                pcm = b''.join(struct.pack('<3f', right/2**23, lfe/2**23, left/2**23)
                               for lfe, left, right in samples)
                self.check_wave(rows, 3, pcm, 96000)

    def test_speaker_ramp_96k(self):
        # Inner OAMD offset 16 and ramp 64 always use 48 kHz ticks.
        # The outer offset adds 7 or 14 PCM samples to that onset.
        payload = points('L', snap=True, timing='0101' + RAMP_64[2:])
        for clock, offset, onset in ((None, 0, 32), ('pcm', 7, 39), ('metadata-48k', 7, 46)):
            with self.subTest(clock=clock):
                cases = fourth_96k_cases(extra=evolution(payload, offset))
                options = ('--target', '5.1', '--overwrite')
                if clock:
                    options += ('--evolution-clock', clock)
                name, data, samples, _ = next(cases)
                rows = self.invoke('render', self.source(name, data), *options)
                self.assertEqual(rows[0].get('evolution_clock'), clock)
                raw = wav_payload(self.wav)
                self.compare(raw, [(left / 2**23 * min(1, max(0, i - onset + 1) / 129), 0, 0, 0, 0, 0)
                                   for i, (_, left, _) in enumerate(samples)])
                # Both MP4 variants return to the middle of the ramp after
                # playing the final AU. The MKV starts inside the initial silence.
                for name, data, _, clock_rate in cases:
                    rows = self.invoke('render', self.source(name, data), *options)
                    spans = [(16, 104), 6, (176, 223), (64, 92)] if clock_rate == 90000 else [(12, 144)]
                    self.check_wave(rows, 6, audible(raw, spans, FRAME_BYTES_51), 96000)

    def test_evolution_duration(self):
        # The duration ends exactly at the AU boundary. The other clock
        # leaves a gap or extends beyond the final AU at 96 kHz.
        layout = self.source('left.json', b'{"speakers":[{"id":7,"azimuth":45,"elevation":0}]}')
        for clock, factor in (('pcm', 1), ('metadata-48k', 2)):
            for code, rate, samples in ((0, 48000, 40), (1, 96000, 80)):
                with self.subTest(rate=rate, clock=clock):
                    scale = factor if code else 1
                    extra = evolution(points('L', snap=True), 7, duration=samples // scale - 7)
                    unit = fourth(THREE, 0, rate=code, values=(64, -96, 32), steps=(14,) * 3, extra=extra)
                    src = self.source('duration.thd', unit)
                    opts = ('--layout-file', layout, '--overwrite', '--evolution-clock')
                    rows = self.invoke('render', src, *opts, clock)
                    first = 7 * scale
                    expected = bytes(4 * first) + struct.pack('<f', -96/512) * (samples - first)
                    self.check_wave(rows, 1, expected, rate)
                    if code:
                        other = 'pcm' if factor == 2 else 'metadata-48k'
                        self.invoke('render', src, *opts, other, error=True)

    @unittest.skipUnless('--binaural' in sys.argv, 'needs the scene binaural backend')
    def test_head_poses_before_edits(self):
        # A repeated frame replaces the preceding pose. Frame zero follows
        # the first restart, even with a non-zero tfdt and an odd 96 kHz origin.
        path = self.source('turn.tsv', b'0 1 0 0 0\n256 0 1 0 0\n256 0 0 0 1\n  \n1107 1 0 0 0\n')
        final = self.source('final.tsv', b'0 1 0 0 0\n256 0 0 0 1\n1107 1 0 0 0\n')
        poses = ('--head-poses', path)
        args = ('--target', 'binaural', '--binaural-filters', 'oar-direct', '--overwrite', *poses)
        for clock in (None, 'pcm', 'metadata-48k'):
            if clock:
                raw, movie = covered_movie96(clock)
                spans = COVERED_RUNS['binaural']
                rate = ('--binaural-96k',)
                timing = ('--evolution-clock', clock)
            else:
                raw, rate, timing = self.raw, (), ()
                spans = [(233, 342), 11, (0, 353), (233, 342)]
                edits = edit_list((233, 109), (-1, 11), (0, 353), (233, 109))
                movie = mp4((self.units, 48000, None, 582), elst=edits)
            with self.subTest(clock=clock):
                base = ('binaural', '--filters', 'oar-direct', *rate, *timing)
                moving = self.render(raw, *base, *poses)
                self.assertNotEqual(moving, self.render(raw, *base))
                self.assertEqual(moving, self.render(raw, *base, '--head-poses', final))
                expected = audible(moving, spans, 8)
                self.assertEqual(self.render(movie, *base, *poses), expected)
                rows = self.invoke('render', self.source('turn.mp4', movie), *args, *timing)
                self.check_wave(rows, 2, expected)
                self.assertEqual((rows[0]['head_pose_rows'], rows[0]['head_pose_rate'], rows[0]['head_pose_origin']),
                                 (4, 48000, 65521 // 2 if clock else 65520))

    @unittest.skipUnless('--binaural' in sys.argv, 'needs the scene binaural backend')
    def test_head_poses_on_selected_track(self):
        # Track zero has a different origin and no fourth presentation.
        # The second track's leading discard applies after head tracking.
        audio = mkv_audio(b'A_TRUEHD', channels=8)
        blocks = [(1, 0, surround(), 0), (2, 0, self.units[:6], -2_000_000, 'ebml', 5),
                  (2, 5, b''.join(self.units[6:]), 0)]
        data = matroska_tracks([audio, audio], blocks)
        source = self.source('tracks.mkv', data)
        pose = self.source('turn.tsv', b'-120 1 0 0 0\n400 0 0 0 1\n')
        args = ('--head-poses', pose)
        expected = self.render(self.raw, 'binaural', *args)[96 * 8:]
        self.assertEqual(self.render(data, 'binaural', '--stream', '1', *args), expected)
        rows = self.invoke('render', source, '--target', 'binaural', '--stream', '1', *args)
        self.assertEqual((rows[0]['stream'], rows[0]['head_pose_origin']), (1, 65520))
        self.check_wave(rows, 2, expected)

    @unittest.skipUnless('--binaural' in sys.argv, 'needs the scene binaural backend')
    def test_head_pose_input_errors(self):
        source = self.source('turn.thd', self.raw)
        args = ('--target', 'binaural', '--overwrite', '--head-poses')
        self.wav.write_bytes(b'previous wav')
        self.sidecar.write_bytes(b'previous report')
        raw = self.root / 'rejected.f32le'
        for row in (b'', b'0 2 0 0 0', b'10 1 0 0 0\n9 1 0 0 0', b'0 1 0 0 0 extra', b'0 1-0-0-0',
                    b'9223372036854775807 1 0 0 0'):
            with self.subTest(row=row):
                path = self.source('invalid.tsv', row)
                self.invoke('render', source, *args, path, error=True)
                result = subprocess.run([self.exe, '--target', 'binaural', '--head-poses', path, source, raw],
                                        capture_output=True)
                self.assertEqual(result.returncode, 1)
                self.assertFalse(raw.exists())
        for path in (self.wav, self.sidecar):
            path.write_bytes(b'0 1 0 0 0\n')
            self.invoke('render', source, *args, path, error=True)

    @unittest.skipUnless('--binaural' in sys.argv, 'needs the scene binaural backend')
    def test_binaural_96k(self):
        extra = evolution(points('L', snap=True), 0)
        unsupported = self.source('88k.thd', fourth(THREE, 0, rate=9, extra=extra))
        self.invoke('render', unsupported, '--target', 'binaural', error=True)
        # The last AU has 63 valid samples. Its final even sample still
        # contributes to the output. All 112 frames arrive during drain.
        cases = fourth_96k_cases(extra=extra)
        name, data, samples, _ = next(cases)
        rows = self.invoke('render', self.source(name, data), '--target', 'binaural')
        self.assertEqual((rows[0]['sample_rate'], rows[1]['delay_samples']), (96000, 295))
        self.assertEqual((rows[-1]['frames'], rows[-1]['source_frames']), (3, len(samples)))
        raw = self.render(data, 'binaural', '--binaural-96k')
        self.assertTrue(any(raw))
        self.assertEqual(len(raw), 112 * 8)
        self.check_wave(rows, 2, raw)
        for name, data, _, clock_rate in cases:
            with self.subTest(input=name):
                rows = self.invoke('render', self.source(name, data), '--target', 'binaural', '--overwrite')
                # The MP4 replay decodes all three AUs twice. The Matroska
                # lace is decoded once, including the hidden samples.
                movie = clock_rate == 90000
                spans = [(8, 52), 3, (88, 112), (32, 46)] if movie else [(6, 72)]
                self.check_wave(rows, 2, audible(raw, spans, 8))
                self.assertEqual(rows[-1]['exported_edit_silence'], 3 if movie else 0)
                self.assertEqual(rows[-1]['source_frames'], len(samples) * (2 if movie else 1))

    @unittest.skipUnless('--binaural' in sys.argv, 'needs the scene binaural backend')
    def test_binaural_replays_96k(self):
        # First jump back before the filter delay, play through the drain,
        # then restore an interior checkpoint with both filters running.
        units = [fourth(THREE, 0, rate=1, values=levels(0), steps=(14,) * 3,
                        extra=evolution(points('L', 'R', snap=True), 0))]
        units.extend(minor(i, levels(i), size=80) for i in range(1, 30))
        raw = self.render(b''.join(units), 'binaural', '--binaural-96k')
        edits = [(-1, 3), (1513, 272), (-1, 3), (61, 1000), (2373, 27), (451, 796), (-1, 5)]
        duration = sum(n for _, n in edits)
        data = mp4((units, 96000, None, duration), movie_clock=96000, elst=edit_list(*edits), rate=96000)
        rows = self.invoke('render', self.source('replay.mp4', data), '--target', 'binaural')
        # Project media endpoints independently. Equal three-tick empty edits
        # yield two and one output frames at their respective movie positions.
        spans = [2, (757, 893), 1, (31, 531), (1187, 1200), (226, 624), 2]
        self.check_wave(rows, 2, audible(raw, spans, 8))
        end = rows[-1]
        self.assertEqual((rows[1]['leading_silence'], end['exported_leading_silence'],
                          end['exported_edit_silence']), (2, 2, 5))
        self.assertGreater(end['frames'], len(units))
        self.assertEqual(end['source_frames'], end['frames'] * 80)

    @unittest.skipUnless('--binaural' in sys.argv, 'needs the scene binaural backend')
    def test_binaural_evolution_clock(self):
        data = motion96((7, 11))
        src = self.source('motion.thd', data)
        options = ('--target', 'binaural', '--binaural-filters', 'oar-direct', '--overwrite')
        self.invoke('render', src, *options, error=True)
        outputs = []
        for clock in ('pcm', 'metadata-48k'):
            args = ('--evolution-clock', clock)
            rows = self.invoke('render', src, *options, *args)
            self.assertEqual(rows[0]['evolution_clock'], clock)
            expected = self.render(data, 'binaural', '--binaural-96k', '--filters', 'oar-direct', *args)
            self.check_wave(rows, 2, expected)
            outputs.append(expected)
        self.assertNotEqual(*outputs)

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
        # Elementary offsets restart per programme. Packet numbers belong to the track.
        self.assertEqual([r['packet'] for r in rows if r['type'] == 'frame'],
                         [9] * 4 + list(range(10, 16)) + [16] * 4)
        pcm = self.render(second)
        rows = self.invoke('render', mkv, '--target', '5.1', '--segment', '1', '--overwrite')
        self.check_wave(rows, 6, pcm[48*stride:304*stride] + pcm[400*stride:])
        self.invoke('decode', mkv, '--segment', '2', '--scene', '--overwrite', error=True)

    def test_split_programme_packet_coordinates(self):
        _, second = segmented_track(self.units)
        # The restart length spans two Blocks. The initial AU and the
        # next one begin in packets 1 and 3 of the full track.
        data = matroska((0, self.raw, 0), (51, second[:1], 0), (52, second[1:8], 0), (52, second[8:], 0))
        rows = self.invoke('inspect', self.source('split.mkv', data), '--segment', '1')
        first, following = [row for row in rows if row['type'] == 'frame'][:2]
        size = len(access_units(second)[0])
        self.assertEqual((rows[0]['segment_pts'], first['packet_pts'], first['packet'], first['packet_offset']),
                         (176, 176, 1, 0))
        self.assertEqual((following['packet_pts'], following['packet'], following['packet_offset'],
                          following['source_byte_offset']), (177, 3, size - 8, size))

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

    def test_empty_edits_and_replay(self):
        edits = edit_list((-1, 1), (-1, 2), (300, 60), (-1, 5), (40, 60), (-1, 7))
        movie = self.source('gaps.mp4', mp4((self.units, 48000, None, 135), elst=edits))
        spans = [3, (300, 353), 5, (40, 100), 7]
        rows = self.invoke('render', movie, '--target', '5.1')
        self.check_wave(rows, 6, audible(self.render(self.raw), spans, FRAME_BYTES_51))
        segment, = [row for row in rows if row['type'] == 'segment']
        self.assertEqual(segment['leading_silence'], 3)
        self.assertEqual((rows[-1]['exported_leading_silence'], rows[-1]['exported_edit_silence']), (3, 15))
        slots = b''.join(struct.pack('<3f', 64/512, -96/512, (32 + i//40)/512) for i in range(353))
        rows = self.invoke('decode', movie, '--scene', '--overwrite')
        self.check_wave(rows, 3, audible(slots, spans, 12))
        self.assertEqual(self.invoke('inspect', movie)[-1]['frames'], len(self.units))

    def test_exported_silence_after_codec_padding(self):
        # The first media edit falls entirely in the encoder padding.
        # In the speaker mix samples 40..45 are themselves zero, yet they
        # are valid media and end the prefix of empty edits.
        cases = [([(-1, 2), (355, 2), (-1, 3), (40, 6), (-1, 5)], [5, (40, 46), 5], 2, 5, 10),
                 ([(355, 2), (-1, 5)], [5], 0, 5, 5),
                 ([(-1, 65537), (40, 6)], [65537, (40, 46)], 65537, 65537, 65537)]
        slots = b''.join(struct.pack('<3f', 64/512, -96/512, (32 + i//40)/512) for i in range(353))
        speakers = self.render(self.raw)
        for edits, spans, nominal, leading, total in cases:
            duration = sum(n for _, n in edits)
            movie = self.source('padding.mp4', mp4((self.units, 48000, None, duration), elst=edit_list(*edits)))
            for command, args, pcm, channels in [('decode', ('--scene',), slots, 3),
                                                 ('render', ('--target', '5.1'), speakers, 6)]:
                with self.subTest(edits=edits, command=command):
                    rows = self.invoke(command, movie, *args, '--overwrite')
                    self.check_wave(rows, channels, audible(pcm, spans, 4 * channels))
                    self.assertEqual(rows[1]['leading_silence'], nominal)
                    self.assertEqual((rows[-1]['exported_leading_silence'], rows[-1]['exported_edit_silence']),
                                     (leading, total))
            report = self.invoke('inspect', movie)
            self.assertEqual(report[1]['leading_silence'], nominal)
            self.assertEqual((report[-1]['exported_leading_silence'], report[-1]['exported_edit_silence']), (0, 0))

    @unittest.skipUnless(hasattr(signal, 'SIGXFSZ'), 'requires a child process file size limit')
    def test_split_empty_edits_exceed_byte_clock(self):
        import resource

        def bounded_output():
            resource.setrlimit(resource.RLIMIT_FSIZE, (4096, 4096))
            resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
            signal.signal(signal.SIGXFSZ, signal.SIG_DFL)

        # Each individual gap fits in a signed file offset at 12 bytes
        # per frame. Their sum does not. Writing even the first gap would
        # terminate the process with SIGXFSZ instead of a normal rejection.
        edits = edit_list((0, 2), (-1, 1 << 59), (5, 6), (-1, 1 << 59), version=1)
        movie = self.source('wide.mp4', mp4((self.units, 48000, None, 0), elst=edits))
        self.assertEqual(self.invoke('inspect', movie)[-1]['frames'], len(self.units))
        self.wav.write_bytes(b'previous output')
        call = subprocess.run([self.cli, 'decode', movie, '--scene', '--output', self.wav, '--overwrite'],
                              capture_output=True, text=True, preexec_fn=bounded_output, timeout=5)
        self.assertEqual(call.returncode, 1, call.stderr)
        self.assertEqual(self.wav.read_bytes(), b'previous output')
        self.assertFalse(self.sidecar.exists())

    def verify_audio(self, case, label, failures):
        tool = Path(__file__).resolve().parents[1] / 'tools' / 'verify_audio.py'
        manifest = self.root / 'cases.json'
        manifest.write_text(json.dumps({'schema_version': 1, 'cases': [case]}))
        call = subprocess.run([sys.executable, '-B', tool, manifest, '--cli', self.cli,
                               '--work', self.root / label], capture_output=True, text=True)
        self.assertEqual(call.returncode, int(bool(failures)), call.stderr or call.stdout)
        report = json.loads(call.stdout)
        segment = report['cases'][0]['segments'][0]
        self.assertEqual(segment['failures'], failures)
        self.assertEqual(segment['samples']['sidecar'], case['segments'][0]['samples'])
        kind = case['segments'][0]['reference']['kind']
        self.assertEqual(report['summary']['passed_by_reference_kind'][kind], int(not failures))

    def verify_signals(self, mode, source, identities, row, mask, label, failures):
        count = len(row)
        fmt = struct.pack('<HHIIHHHHI', 0xfffe, count, 48000, 48000 * count * 3, count * 3,
                          24, 22, 24, mask) + bytes.fromhex('0100000000001000800000aa00389b71')
        ref = self.source('reference.wav', wave_with_fact(fmt, 40, encode_pcm24([row] * 40)))
        case = {'id': mode, 'input': {'path': source.name},
                'command': ['decode', '{input}', '--' + mode, '-o', '{output}'],
                'segments': [{'sample_rate': 48000, 'samples': 40, **identities,
                              'reference': {'kind': 'independent', 'wav': ref.name}, 'pcm': {'mode': 'exact'}}]}
        self.verify_audio(case, label, failures)

    def test_verify_compatibility_surrounds(self):
        row = (1, 2, 3, 4, 5, 6)
        source = self.source('surround.thd', six_channel(15, row))
        speakers = ['front_left', 'front_right', 'centre', 'lfe', 'surround_left', 'surround_right']
        self.verify_signals('base', source, {'speakers': speakers}, row, 0x60f, 'side', [])
        self.verify_signals('base', source, {'speakers': speakers}, row, 0x3f, 'rear', ['reference_speaker_identity'])
        speakers[-2:] = ['side_left', 'side_right']
        self.verify_signals('base', source, {'speakers': speakers}, row, 0x60f, 'wrong-role', ['speaker_identity'])

    def test_verify_fourth_slot_order(self):
        # C, LFE, middle and upper ISF rings, two dynamic signals.
        source = self.source('mixed.thd', fourth(MIXED, 0))
        slot = dict(bed_instance=0, bed_role=0, isf_format=0, isf_ring=0, isf_number=0, dynamic_ordinal=0)
        slots = [dict(slot, kind=2, bed_role=role) for role in (2, 3)]
        slots += [dict(slot, kind=3, isf_format=2, isf_ring=ring, isf_number=n)
                  for ring, size in enumerate((7, 3)) for n in range(1, size + 1)]
        slots += [dict(slot, kind=4, dynamic_ordinal=n) for n in range(2)]
        row = list(range(1, 15))
        self.verify_signals('scene', source, {'slots': slots}, row, 0, 'mixed', [])
        wrong_ring = slots.copy()
        wrong_ring[2], wrong_ring[9] = wrong_ring[9], wrong_ring[2]
        self.verify_signals('scene', source, {'slots': wrong_ring}, row, 0, 'swapped-isf', ['slot_identity'])
        row[-2], row[-1] = row[-1], row[-2]
        self.verify_signals('scene', source, {'slots': slots}, row, 0, 'swapped-pcm', ['pcm_not_exact'])

    def test_verify_delayed_final_mix(self):
        # Exercise the single-output sidecar with an authored 13-frame delay.
        delayed = self.source('delay.mp4', mp4((self.units, 48000, None, 366),
                                               elst=edit_list((-1, 13), (0, 353))))
        self.invoke('render', delayed, '--target', '5.1')
        raw = self.source('source.thd', self.raw)
        speakers = ['front_left', 'front_right', 'centre', 'lfe', 'surround_left', 'surround_right']
        reference = {'kind': 'final_mix', 'target': '5.1', 'wav': self.wav.name, 'offset_frames': 13}
        case = {'id': 'delayed', 'input': {'path': raw.name},
                'command': ['render', '{input}', '--target', '5.1', '-o', '{output}'],
                'segments': [{'sample_rate': 48000, 'samples': 353, 'speakers': speakers,
                              'reference': reference, 'pcm': {'mode': 'exact'}}]}
        self.verify_audio(case, 'aligned', [])
        speakers[0], speakers[1] = speakers[1], speakers[0]
        self.verify_audio(case, 'swapped', ['speaker_identity'])

    def test_replay_checkpoint_budget(self):
        # Reverse 160 AU excerpts, then alternate repeated starts with
        # forward jumps past the original frontier and back to the head.
        units = access_units(stream(192 * 40))
        edits = [(i * 40 + 3, 6) for i in reversed(range(160))]
        edits += [(7150, 42), (135, 15), (135, 15), (0, 2), (7660, 20), (100, 20), (7660, 20)]
        duration = sum(n for _, n in edits)
        source = self.source('replays.mp4', mp4((units, 48000, None, duration), elst=edit_list(*edits)))
        rows = self.invoke('decode', source, '--scene')
        expected = b''.join(struct.pack('<3f', *(v / 512 for v in levels(i // 40)))
                            for start, n in edits for i in range(start, start + n))
        self.check_wave(rows, 3, expected)
        self.assertLessEqual(rows[-1]['replay_states'], 128)
        self.assertGreaterEqual(rows[-1]['replay_preroll'], 40)
        # Inspection still visits the coded track once.
        report = self.invoke('inspect', source)
        self.assertEqual(report[-1]['frames'], len(units))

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

    def test_inspect_split_packets(self):
        # Include both an aligned boundary at AU 3 and a split length field
        # at AU 1. The Matroska file also cuts inside AU 1 with a Block that
        # holds no AU start, and inside the major sync of AU 8. Each frame row
        # names the demuxed packet with its AU's first byte and its clock.
        starts = [sum(map(len, self.units[:i])) for i in range(len(self.units))]
        splits = {'split.mkv': (starts[1] + 1, starts[1] + 300, starts[3], starts[4] + 20, starts[8] + 5),
                  'split.mp4': (starts[1] + 1, starts[3], starts[4] + 20, starts[7] + 400),
                  'timed.mp4': (1, 4, 8, starts[1], starts[7] + 1, starts[7] + 400)}
        for name, offsets in splits.items():
            pieces, frames = cut(self.raw, *offsets)
            edges = [0, *offsets]
            owner = [max(k for k, edge in enumerate(edges) if edge <= start) for start in starts]
            mp4_file = name.endswith('.mp4')
            if mp4_file:
                # Sample times on the 48 kHz media clock.
                if name == 'timed.mp4':
                    frames = [10, 10, 10, 10, 255, 25, 40]
                times = [sum(frames[:k]) for k in range(len(frames))]
                source = self.source(name, mp4((pieces, 48000, None, 360, frames)))
            else:
                # Block times relative to the cluster at 125 ms.
                ms = clock(frames)
                times = [125 + t for t in ms]
                source = self.source(name, matroska(*[(t, piece, 0) for t, piece in zip(ms, pieces)]))
            with self.subTest(source=name):
                report = self.invoke('inspect', source)
                self.assertEqual(report[0]['time_base'], [1, 48000 if mp4_file else 1000])
                rows = [r for r in report if r['type'] == 'frame']
                self.assertEqual([r['source_byte_offset'] for r in rows], starts)
                self.assertEqual([(r['packet'], r['packet_offset'], r['packet_pts']) for r in rows],
                                 [(k, start - edges[k], times[k]) for k, start in zip(owner, starts)])
                positions = {r['packet']: r['packet_position'] for r in rows}
                self.assertEqual(sorted(positions.values()), [positions[k] for k in sorted(positions)])
                if mp4_file:
                    self.assertEqual([positions[k] - positions[0] for k in sorted(positions)],
                                     [edges[k] for k in sorted(positions)])
                else:
                    # Without a declared duration, only the first lace has a
                    # timestamp. All laces point to the same Block.
                    laced = self.source('laces.mkv', matroska((0, pieces, 0, 'xiph', None)))
                    rows = [r for r in self.invoke('inspect', laced) if r['type'] == 'frame']
                    self.assertEqual([(r['packet'], r['packet_pts']) for r in rows],
                                     [(k, 125 if k == 0 else None) for k in owner])
                    self.assertEqual(len({r['packet_position'] for r in rows}), 1)

    def test_inspect_covered_movie_clocks(self):
        # Inspection reports each coded AU once. Its absolute packet PTS
        # and its unwrapped source position have different origins.
        _, movie = covered_movie96('pcm')
        source = self.source('coverage.mp4', movie)
        rows = self.invoke('inspect', source)
        self.assertEqual(rows[0]['time_base'], [1, 90000])
        frames = [r for r in rows if r['type'] == 'frame']
        self.assertEqual([(r['output_sample'], r['frames']) for r in frames],
                         [(65521 + 80 * i, 17 if i == 39 else 80) for i in range(40)])
        # The AU containing the swap and the one restoring the original
        # routing each begin with one byte in the preceding packet.
        self.assertEqual([(i, r['sample_offset'], r['packet_pts'] - (1 << 54) - 13)
                          for i, r in enumerate(frames) if r['sample_offset'] is not None],
                         [(0, 7, 0), (11, 13, 375), (28, 9, 1050)])

    def test_inspect_split_fragments(self):
        # A one-byte sample, two samples crossing a companion track's run,
        # then a second split length field at the last moof boundary.
        u = self.units
        starts = [sum(map(len, u[:i])) for i in range(len(u))]
        edges = [0, 1, starts[3] + 5, starts[7] + 1]
        pieces, _ = cut(self.raw, *edges[1:])
        head, body, tail, last = pieces
        other = surround()
        init = initialization(mp4((u, 48000, None, 0), ([other], 48000, None, 0)), tracks=2)
        first = fragment(1, (1, 0, [head]))
        middle = fragment(2, (1, 40, [body]), (2, 0, [other]), (1, None, [tail]), durations=[120, 40, 160])
        end = fragment(3, (1, 320, [last]))
        data = init + first + middle + end
        offsets = [len(init + first) - len(head), len(init + first + middle) - len(body + other + tail),
                   len(init + first + middle) - len(tail), len(data) - len(last)]
        pts = [0, 40, 160, 320]
        owner = [0, 1, 1, 1, 2, 2, 2, 2, 3]
        source = self.source('split-fragments.mp4', data)
        rows = [r for r in self.invoke('inspect', source, '--stream', '0') if r['type'] == 'frame']
        self.assertEqual([(r['source_byte_offset'], r['packet'], r['packet_position'], r['packet_offset'],
                           r['packet_pts']) for r in rows],
                         [(start, k, offsets[k], start - edges[k], pts[k]) for k, start in zip(owner, starts)])
        signals = b''.join(struct.pack('<3f', 64/512, -96/512, (32 + i//40)/512) for i in range(353))
        self.check_wave(self.invoke('decode', source, '--scene', '--stream', '0'), 3, signals)
        if self.has_extract:
            coded = self.root / 'extracted.thd'
            self.invoke('extract', source, '--stream', '0', '-o', coded)
            self.assertEqual(coded.read_bytes(), self.raw)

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
        for code, rate, size in ((0, 48000, 40), (1, 96000, 80)):
            with self.subTest(rate=rate):
                unit = fourth(THREE, 0, rate=code, values=(64, -96, 32), steps=(14,) * 3, extra=extra)
                raw = self.source('untimed.thd', unit)
                self.invoke('render', raw, '--target', '5.1', '--overwrite', error=True)
                rows = self.invoke('render', raw, '--target', '5.1', '--assume-au-offset', '--overwrite')
                self.assertTrue(rows[0]['assume_au_offset'])
                self.check_wave(rows, 6, struct.pack('<6f', -96/512, 0, 0, 0, 0, 0) * size, rate)

    @unittest.skipUnless('--binaural' in sys.argv, 'needs the scene binaural backend')
    def test_binaural_replays(self):
        # The first replay resumes from the first AU and drains the filter.
        # Later passes revisit both the same offset and the short final AU.
        spans = [9, (55, 90), 5, (0, 353), 7, (85, 116), (85, 100), (344, 353), 11]
        edits = [(-1, s) if isinstance(s, int) else (s[0], s[1] - s[0]) for s in spans]
        duration = sum(n for _, n in edits)
        source = self.source('replays.mp4', mp4((self.units, 48000, None, duration), elst=edit_list(*edits)))
        rows = self.invoke('render', source, '--target', 'binaural')
        self.check_wave(rows, 2, audible(self.render(self.raw, 'binaural'), spans, 8))
        self.assertEqual((rows[-1]['exported_leading_silence'], rows[-1]['exported_edit_silence']), (9, 32))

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
    TruehdCliTests.has_extract = '--no-extract' not in sys.argv
    if not TruehdCliTests.has_extract:
        sys.argv.remove('--no-extract')
    TruehdCliTests.has_isf = '--isf' in sys.argv
    if TruehdCliTests.has_isf:
        sys.argv.remove('--isf')
    if '--binaural' in sys.argv:
        sys.argv.remove('--binaural')
    unittest.main()
