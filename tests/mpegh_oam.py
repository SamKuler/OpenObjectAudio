# SPDX-License-Identifier: Apache-2.0
"""Dry MPEG-H object and bed signals, metadata histories and media edits."""
from itertools import product
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

from coded_mp4_fixture import box, movie, streams_command
from fixtures import mpegh_oam as oam
from fixtures.mpegh_bed import compare
from fixtures.mpegh_fd import N, align, bits, reference
from fixtures.mpegh_history import HISTORY
from mpegh_bed import mhas
from mpegh_fd_cli import MOVIE, TRACK, history_with_extension, roll_extension
from mpegh_mp4 import SYNC, TRIM, packet, wrap


LEFT = ((20, 0, 3, 32), (-20, 0, 3, 20))
RIGHT = ((-20, 0, 3, 8), (20, 0, 3, 32))
TRIMS = (255, N, 511, -513, 0, -N, -1)


def priority_program(bare):
    # A moving CPE with sparse 256-sample OAM. L/R swaps use 7-bit
    # coordinate differences but priority changes saturate at 4 bits.
    w = oam.word
    left, right = oam.intra(LEFT), oam.intra(RIGHT)
    x = '1' '101' '1' + w(40, 7) + '001' + w(24, 7)
    y = '1' '101' '1' + w(-40, 7) + '001' + w(-12, 7)
    delta = '00' + x + '1' + w(7, 4) + y + '1' + w(-7, 4)
    absolute = '01' + ''.join('1' + ''.join(w(v, b) for v, b in zip(row, oam.WIDTHS)) + w(priority, 3)
                              for row, priority in zip(RIGHT, (6, 1)))
    priority_only = '00' '1' '000' '0000' '1' '01' '0'
    payloads = (align('1' + left + '1101' + '01' + right + '00000111' + '0'),
                align('01' + delta + '01' + absolute), None, b'',
                align('1' + left + '01100' + '01' + priority_only + '0'),
                align('0001' + right + '1000'), align('0001' '00' + x + y))
    cfg = oam.config(sequence='P', preroll=True, fragmented=True, oam=align('10' '000011' '011'))
    prior = history_with_extension(0, '0' + oam.extension(align('0001' + right + '1011'), segment='11'))
    start = roll_extension(cfg if bare else b'', prior=prior)
    units = []
    for i, (payload, trim) in enumerate(zip(payloads, TRIMS)):
        metadata = oam.extension(payload, segment='11' if payload else '')
        au = history_with_extension(i, (start if not i else '0') + metadata)
        if bare:
            units.append(au)
        else:
            code = (0xa000 if trim > 0 else 0x8000) + abs(trim)
            prefix = packet(1, cfg) if not i else b''
            units.append(prefix + (packet(17, code.to_bytes(2, 'big')) if trim else b'') + packet(2, au))
    return cfg, units


def priority_reference():
    # The hidden AU contributes overlap but no delivered interval.
    return reference([HISTORY[0][1], *(row for _, row in HISTORY[:len(TRIMS)])])[N:]


class ObjectFile(unittest.TestCase):
    def decode(self, data, *options, reject=False, profile='mpegh-oam'):
        with tempfile.TemporaryDirectory() as tmp:
            source, target = Path(tmp) / 'input', Path(tmp) / 'out.f32le'
            source.write_bytes(data)
            result = subprocess.run([*streams_command(self.tool), 'decode', profile, source, target, *options],
                                    capture_output=True)
            self.assertEqual(result.returncode, int(reject), result.stderr)
            if reject:
                self.assertFalse(target.exists())
                self.assertFalse(result.stdout)
                return
            return json.loads(result.stdout), target.read_bytes()


class ObjectAudio(ObjectFile):
    def test_priority_track_edits(self):
        dry = priority_reference()
        for bare in (True, False):
            cfg, units = priority_program(bare)
            boxes = box(b'mhaC', bytes([1, cfg[0], 2, 0, len(cfg)]) + cfg) if bare else b''
            trims = (0,)*len(units) if bare else TRIMS
            expected, ticks = [], []
            for i, trim in enumerate(trims):
                expected += dry[i*N+max(trim, 0):(i+1)*N+min(trim, 0)]
                ticks.append((len(expected)+24)//48 - sum(ticks))
            # At 1 kHz the first cut straddles an AU boundary. Replay
            # after a silent edit and a backwards jump to the first sample.
            start = ticks[0]-1
            excerpt = expected[48*start:48*start+170]
            edited = excerpt + [(0., 0.)]*15 + expected[:293] + excerpt
            for origin in (None, 2**35):
                with self.subTest(bare=bare, origin=origin):
                    t = origin or 0
                    data, _ = movie(units, ticks, b'mha1' if bare else b'mhm1', boxes,
                                    scale=1000, movie_scale=48000, start=origin, edit_version=1,
                                    sync=[True]+[False]*(len(units)-1),
                                    edits=[(170, t+start), (15, -1), (293, t), (170, t+start)])
                    for options, samples in ((TRACK, expected), (MOVIE, edited)):
                        info, pcm = self.decode(data, *options)
                        self.assertEqual((info['object_count'], info['embedded_preroll_units'],
                                          info['frames']), (2, 1, len(samples)))
                        compare('OAM', pcm, samples, speakers=['X', 'Y'])

    def check(self, data, expected, *options, bed=False, embedded=0, units=2):
        report, pcm = self.decode(data, *options)
        speakers = ['L', 'R'] if bed else []
        objects = [f'object {i}' for i in range(len(expected[0]) - len(speakers))]
        fields = dict(profile='mpegh_oam_fd', sample_rate=48000, channels=len(expected[0]),
                      bed_channels=len(speakers), object_count=len(objects), speakers=speakers,
                      cicp_layout=2 if bed else 0, cicp_speakers=[0, 1] if bed else [],
                      frames=len(expected), access_units=units, dependent_access_units=1,
                      embedded_preroll_units=embedded)
        self.assertEqual({k: report[k] for k in fields}, fields)
        compare('OAM', pcm, expected, speakers=speakers + objects)
        return report

    def test_object_and_mixed_signals(self):
        for bed in (False, True):
            expected = oam.reference(bed)
            for step in (1024, 512, 256):
                with self.subTest(bed=bed, step=step):
                    cfg = oam.config(bed, step=step)
                    self.check(mhas(cfg, *oam.frames(bed, step=step)), expected, bed=bed)
            # A terminal extension cannot introduce an object signal group.
            self.decode(mhas(oam.config(bed, last=True), *oam.frames(bed, last=True)), reject=True)

    def test_group_assignment(self):
        cfg, a, b = oam.grouped()
        self.check(mhas(cfg, a, b), oam.grouped_reference())
        # Same three signals but the CPE would span a 1 + 2 partition.
        raw = bits(cfg)
        crossed = align(raw[:31] + '00100000' '00100001' + raw[47:])
        # Move both extensions before the first CPE. Each OAM has
        # to be at the start of its own group.
        base = 47 + 5  # group directory, element count, element lengths flag
        pair = base + 28
        second = pair + len(oam.ELEMENT['P'])
        misplaced = align(raw[:pair] + raw[second:second+28] + raw[pair:second] + raw[second+28:])
        missing = align(raw[:47] + '0010' + raw[51:second] + raw[second+28:])
        for config in (crossed, misplaced, missing):
            self.decode(mhas(config, a, b), reject=True)
        # Declaring the second group nonuniform adds height and depth.
        # The original single-object payload is now too short.
        nonuniform = bits(oam.grouped(nonuniform=True)[0])
        mixed = align(raw[:second] + nonuniform[second:])
        self.decode(mhas(mixed, a, b), profile='mpegh-oam-spread', reject=True)

    def test_multiple_channel_groups(self):
        names = ['C', 'LFE', 'Rs', 'Ls', 'L', 'R']
        for bare in (True, False):
            cfg, a, b = oam.grouped(channel_groups=oam.SPLIT_BED, lengths=True, preroll=bare)
            dry = oam.split_reference(bare)
            report, pcm = self.decode(mhas(cfg, a, b))
            self.assertEqual((report['profile'], report['cicp_layout'], report['speakers'], report['cicp_speakers']),
                             ('mpegh_oam_fd', 0, names, [2, 3, 5, 4, 0, 1]))
            self.assertEqual((report['bed_channels'], report['object_count'], report['channels']), (6, 3, 9))
            compare('OAM', pcm, dry, speakers=names + ['X', 'Y', 'Z'])
            units = [a, b] if bare else [mhas(cfg, a), packet(2, b)]
            boxes = box(b'mhaC', bytes([1, cfg[0], 2, 0, len(cfg)]) + cfg) if bare else b''
            for origin in (None, 2**36):
                data, _ = wrap(*units, codec=b'mha1' if bare else b'mhm1', boxes=boxes, start=origin,
                               sync=[True, False], edits=[(111, (origin or 0)+N-47)], edit_version=1)
                _, cut = self.decode(data, *MOVIE)
                stride = 4 * report['channels']
                self.assertEqual(cut, pcm[stride*(N-47):stride*(N+64)])

        # Keep the same payloads. Move the dedicated LFE onto C, alias
        # the front pair in two groups or use two rear pairs with one role.
        centre, surround, front = oam.SPLIT_BED
        from fixtures.mpegh_explicit import flexible
        for groups in (((flexible((3, False), (2, False)), centre[1]), surround, front),
                       (centre, ('', surround[1]), front),
                       (centre, (flexible((8, True)), surround[1]), (flexible((41, True)), front[1]))):
            self.decode(mhas(*oam.grouped(channel_groups=groups)), reject=True)

    def test_single_object(self):
        # One object omits all fixed/common bits and keeps spread mutable.
        cfg = oam.config(sequence='S', step=N)
        first = oam.au(0, align(oam.intra((oam.END[1],))), sequence='S')
        gain_only = '00' '1' '001' '000' '1' '010' '0'
        second = oam.au(1, align(gain_only), sequence='S')
        self.check(mhas(cfg, first, second), [(a,) for a, _ in oam.reference()])

    def test_paired_objects_and_bed_layout(self):
        cfg = oam.config(True, sequence='P', reference=6, step=N)
        frames = [oam.au(i, payload, True, sequence='P') for i, payload in enumerate(oam.metadata(N))]
        self.check(mhas(cfg, *frames), oam.reference(True), bed=True)

        # Keep the two CPEs but repartition the four signals into 1+3.
        # Even with metadata for all three objects the first pair straddles
        # the boundary between the mono bed and the object group.
        groups = '000' '00000' '1' '00' '000001' '001' '00010'
        header = bits(cfg)
        invalid = align(header[:31] + groups + header[31 + len(groups):])
        payload = align(oam.intra((*oam.START, oam.END[0])))
        self.decode(mhas(invalid, oam.au(0, payload, True, sequence='P')), reject=True)

    def test_hidden_overlap_and_preroll(self):
        cfg = oam.config(True)
        first, second = oam.frames(True)
        expected = oam.reference(True)[N:]
        self.check(mhas(cfg, first, second), expected, '--preroll', '1', bed=True, units=1)
        # A complete head trim still consumes both the arithmetic and
        # object histories, and preserves the preceding synthesis tail.
        data = SYNC + packet(1, cfg) + packet(17, b'\xa4\0') + packet(2, first) + packet(2, second)
        self.check(data, expected, bed=True, units=1)
        self.decode(mhas(cfg, second), reject=True)

    def test_receiver_delay(self):
        # These are dry signals before any receiver format conversion.
        # Both compensation flags preserve the same source sample clock.
        for preroll in (False, True):
            cfg = oam.config(True, preroll=preroll, delay=True)
            data = mhas(cfg, *oam.frames(True, preroll=preroll))
            self.check(data, oam.reference(True, preroll=preroll), bed=True, embedded=int(preroll))

    def test_metadata_config(self):
        # Explicit frameLength=15 and hasCoreLength=1 describe the same
        # 1024-sample clock. The three tool flags follow frameLength.
        frames = oam.frames(step=N)
        self.check(mhas(oam.config(oam=b'\x8f\x20'), *frames), oam.reference())
        self.decode(mhas(oam.config(oam=b'\x8f'), *frames), reject=True)

    def test_default_length(self):
        payload, update = oam.metadata()
        frames = (oam.au(0, payload, use_default=True), oam.au(1, update))
        size = len(payload)
        self.check(mhas(oam.config(default=size), *frames), oam.reference())
        for n in (0, size - 1, size + 1):
            with self.subTest(default=n):
                self.decode(mhas(oam.config(default=n), *frames), reject=True)

    def test_absent_or_empty_dependent_oam(self):
        # Empty elements omit both segment bits. The following spectra
        # still supply fresh object signals, after a discrete stereo bed.
        cfg = oam.config(True, fragmented=True)
        first = oam.au(0, oam.metadata()[0], True, segment='11')
        for payload in (None, b''):
            with self.subTest(payload=payload):
                second = oam.au(1, payload, True)
                self.check(mhas(cfg, first, second), oam.reference(True), bed=True)
                self.decode(mhas(cfg, first, oam.au(0, payload, True)), reject=True)

    def test_preroll_object_reuse_on_sync_sample(self):
        cfg = oam.config(True, preroll=True, fragmented=True)
        seed, change = oam.metadata()
        hidden = oam.au(0, seed, True, roll='0', segment='11')
        after = oam.au(1, change, True, roll='0', segment='11')
        dry = oam.reference(True, preroll=True)
        for codec, start, missing in product((b'mha1', b'mhm1'), (None, 2**35), (None, b'')):
            bare = codec == b'mha1'
            roll = roll_extension(cfg if bare else b'', prior=hidden)
            entry = oam.au(0, missing, True, roll=roll)
            if bare:
                head, tail = entry, after
                boxes = box(b'mhaC', bytes([1, cfg[0], 2, 0, len(cfg)]) + cfg)
            else:
                head, tail = mhas(cfg, entry), packet(2, after)
                boxes = b''
            with self.subTest(codec=codec, start=start, missing=missing):
                data, _ = wrap(head, tail, codec=codec, boxes=boxes, sync=[True, False], start=start,
                               edits=[(78, (start or 0) + N - 31)], edit_version=1)
                self.check(data, dry[N-31:N+47], *MOVIE, bed=True, embedded=1)

    def test_preroll_reuse_needs_unambiguous_history(self):
        cfg = oam.config(preroll=True)
        seed, change = oam.metadata()
        prior = oam.au(0, seed, roll='0')
        # Each alternative ends at MIDDLE. One changes the earlier
        # target, the other changes the bit layout of the next delta.
        for first, fixed in ((oam.END, False), (oam.START, True)):
            different = align('1' + oam.intra(first) + '1' + oam.intra(oam.MIDDLE, fixed_radius=fixed))
            live = oam.au(0, different, roll='0')
            omitted = oam.au(0, None, roll=oam.roll(prior))
            self.decode(mhas(cfg, live, omitted), reject=True)
            # Explicit intra data establishes the new schedule itself.
            self.decode(mhas(cfg, live, oam.au(0, seed, roll=oam.roll(prior))))
        # An embedded predecessor never authorizes a dynamic update
        # inside the independent outer frame.
        self.decode(mhas(cfg, oam.au(0, change, roll=oam.roll(prior))), reject=True)
        for missing in (None, b''):
            for roll in (roll_extension(prior=None), oam.roll(oam.au(0, missing, roll='0'))):
                self.decode(mhas(cfg, prior, oam.au(0, missing, roll=roll)), reject=True)
            self.decode(mhas(cfg, oam.au(0, missing, roll=oam.roll(oam.au(0, change, roll='0')))),
                        reject=True)

    def test_metadata_segments(self):
        cfg = oam.config(fragmented=True)
        payload, update = oam.metadata()
        first = oam.au(0, payload, segment='11')
        second = oam.au(1, update, segment='11')
        self.check(mhas(cfg, first, second), oam.reference())
        # A complete-looking OAM payload cannot override its segment flags.
        for flags in ('10', '00', '01'):
            with self.subTest(flags=flags):
                self.decode(mhas(cfg, first, oam.au(1, update, segment=flags)), reject=True)
        # One OAM block split over two AUs has no per-AU metadata timeline here.
        self.decode(mhas(cfg, oam.au(0, payload[:4], segment='10'),
                         oam.au(1, payload[4:], segment='01')), reject=True)

    def test_fragment_completion_clock(self):
        from fixtures import mpegh_segments

        option = ('--metadata-timing', 'ooa-end')
        for profile, fixture in (('mpegh-oam', mpegh_segments.objects), ('mpegh-hoa', mpegh_segments.field),
                                 ('mpegh-hoa', mpegh_segments.variable_field)):
            cfg, split, plain = fixture()
            with self.subTest(fixture=fixture.__name__, source='mhas'):
                self.decode(mhas(cfg, *split), profile=profile, reject=True)
                self.decode(mhas(cfg, *split[:-2]), *option, profile=profile, reject=True)
                info, pcm = self.decode(mhas(cfg, *split), *option, profile=profile)
                reference, original = self.decode(mhas(cfg, *plain), profile=profile)
                self.assertEqual(info, dict(reference, metadata_timing='ooa-end'))
                self.assertEqual(pcm, original)

            for codec in (b'mha1', b'mhm1'):
                bare = codec == b'mha1'
                cfg, split, plain = fixture(preroll=bare)
                boxes = box(b'mhaC', bytes([1, cfg[0], 2, 0, len(cfg)]) + cfg) if bare else b''
                for start in (None, 2**35 + 9):
                    # Only 19 samples on each side of the completing AU
                    # remain audible. The hidden fragments still take effect.
                    def track(units, *, early=False):
                        frames = units if bare else [packet(2, au) for au in units]
                        if not bare:
                            frames[0] = packet(1, cfg) + frames[0]
                        offset = (start or 0) + (0 if early else (len(units)-2)*N - 19)
                        return movie(frames, [N]*len(units), codec, boxes, scale=48000,
                                     sync=[True]+[False]*(len(units)-1), start=start, edit_version=1,
                                     edits=[(38, offset)])[0]

                    with self.subTest(fixture=fixture.__name__, codec=codec, start=start):
                        # A cut can end before the missing completion frame.
                        self.decode(track(split[:-2], early=True), *MOVIE, *option, profile=profile, reject=True)
                        _, coded = self.decode(track(plain), *TRACK, profile=profile)
                        info, pcm = self.decode(track(split), *MOVIE, *option, profile=profile)
                        self.assertEqual(info['frames'], 38)
                        width = 4 * info['channels']
                        edge = (len(split)-2)*N
                        self.assertEqual(pcm, coded[width*(edge-19):width*(edge+19)])

    def test_track_and_movie_edits(self):
        # Baseline Level 1 exactly fits the stereo bed and three objects.
        # The random access point restores one group's timeline from AudioPreRoll.
        for codec, grouped in product((b'mhm1', b'mha1'), (None, 0x0c, 0x10)):
            bare = codec == b'mha1'
            preroll = bare or grouped == 0x10
            if grouped:
                cfg, first, second = oam.grouped(bed=True, preroll=preroll, lengths=True,
                                                 reuse_preroll_pair=grouped == 0x10)
                cfg = bytes([grouped]) + cfg[1:]
                expected = oam.grouped_reference(True, preroll)
            else:
                cfg = oam.config(True, preroll=bare)
                first, second = oam.frames(True, preroll=bare)
                expected = oam.reference(True, preroll=bare)
            if bare:
                boxes = box(b'mhaC', bytes([1, cfg[0], 2, 0, len(cfg)]) + cfg)
                ticks = [N, N]
            else:
                boxes = b''
                first = SYNC + packet(1, cfg) + TRIM + packet(2, first)
                second = packet(17, b'\x80\x4f') + packet(2, second)
                ticks = [N - 96, N - 79]
                expected = expected[96:-79]
            edge = ticks[0]
            # Revisit the same dependent media after a cut crossing the AU boundary.
            repeat = expected[edge + 10:edge + 110]
            edited = repeat + [(0.,) * len(expected[0])] * 7 + expected[edge - 32:edge + 33] + repeat
            for start in (None, 2**45 + 7):
                with self.subTest(codec=codec, grouped=grouped, start=start):
                    t = (start or 0) + edge
                    cuts = [(100, t + 10), (7, -1), (65, t - 32), (100, t + 10)]
                    data, _ = wrap(first, second, codec=codec, boxes=boxes, ticks=ticks,
                                   sync=[True, False], start=start, edits=cuts, edit_version=int(start is not None))
                    self.check(data, expected, *TRACK, bed=True, embedded=int(preroll))
                    info = self.check(data, edited, *MOVIE, bed=True, embedded=int(preroll))
                    self.assertEqual((info['decoded_access_units'], info['empty_edit_frames']), (2, 7))

    def test_independent_metadata(self):
        cfg = oam.config()
        first, second = oam.frames()
        # A complete intra update in the first half of an independent AU
        # cannot authorize a differential update in its second half.
        mixed = align('1' + oam.intra(oam.MIDDLE) + '1' + oam.DELTA)
        self.decode(mhas(cfg, first, oam.au(0, mixed)), reject=True)
        # The same rule applies inside a cold embedded AudioPreRoll.
        prior = oam.au(0, mixed, roll='0')
        outer = oam.au(0, oam.metadata()[0], roll=oam.roll(prior))
        self.decode(mhas(oam.config(preroll=True), outer), reject=True)
        self.decode(mhas(cfg, first, second), profile='mpegh-fd', reject=True)

    def test_late_metadata_failure_discards_audio(self):
        cfg = oam.config()
        first, _ = oam.frames()
        _, payload = oam.metadata()
        # Present but no active slots, short final absolute gain,
        # and an extra byte separating the metadata from valid spectra.
        for bad in (b'\0', payload[:-1], payload + b'\0'):
            with self.subTest(payload=bad):
                self.decode(mhas(cfg, first, oam.au(1, bad)), reject=True)

    def test_differential_limits(self):
        # One update per AU. The first object's four fields each traverse
        # the entire code range. A 9-bit difference uses only 7, 5 and 8
        # bits for elevation, radius and gain, respectively.
        cfg = oam.config(step=N)
        first = oam.au(0, align(oam.intra(((-120, 30, 0, 63), oam.START[1]))))

        def change(az=240, el=-60, radius=15, gain=-127):
            fields = ((az, 9), (el, 7), (radius, 5), (gain, 8))
            delta = '00' '1' '111' + ''.join('1' + oam.word(v, w) for v, w in fields) + '0'
            return oam.au(1, align(delta))

        self.check(mhas(cfg, first, change()), oam.reference())
        for args in (dict(az=241), dict(el=-61), dict(radius=-1), dict(gain=-128)):
            with self.subTest(args=args):
                self.decode(mhas(cfg, first, change(**args)), reject=True)

    def test_unsupported_properties(self):
        cfg = oam.config(step=N)
        self.decode(mhas(cfg, oam.au(0, align(oam.intra(oam.START, spread=1)))), reject=True)

    def test_fixed_radius_refresh(self):
        cfg = oam.config(step=N)
        # The absolute update carries no radius. The gain immediately
        # follows elevation and the two dry signals retain their spectra.
        first = oam.au(0, align(oam.intra(oam.START, fixed_radius=True)))
        unchanged = oam.au(1, align('00' '0' '0'))
        self.check(mhas(cfg, first, unchanged), oam.reference())
        absolute = '01' '0' '1' + oam.word(-40, 8) + oam.word(15, 6) + oam.word(-8, 7)
        self.check(mhas(cfg, first, oam.au(1, align(absolute))), oam.reference())
        self.decode(mhas(cfg, first, oam.au(1, align(absolute)[:-1])), reject=True)


if __name__ == '__main__':
    ObjectFile.tool = sys.argv.pop(1)
    unittest.main()
