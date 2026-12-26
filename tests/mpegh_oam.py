# SPDX-License-Identifier: Apache-2.0
"""Dry MPEG-H object and bed signals, metadata histories and media edits."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

from coded_mp4_fixture import box, streams_command
from fixtures import mpegh_oam as oam
from fixtures.mpegh_bed import compare
from fixtures.mpegh_fd import N, align, bits
from mpegh_bed import mhas
from mpegh_fd_cli import MOVIE, TRACK
from mpegh_mp4 import SYNC, TRIM, packet, wrap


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

    def test_track_and_movie_edits(self):
        for codec in (b'mhm1', b'mha1'):
            bare = codec == b'mha1'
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
            edited = repeat + [(0.,) * 4] * 7 + expected[edge - 32:edge + 33] + repeat
            for start in (None, 2**45 + 7):
                with self.subTest(codec=codec, start=start):
                    t = (start or 0) + edge
                    cuts = [(100, t + 10), (7, -1), (65, t - 32), (100, t + 10)]
                    data, _ = wrap(first, second, codec=codec, boxes=boxes, ticks=ticks,
                                   sync=[True, False], start=start, edits=cuts, edit_version=int(start is not None))
                    self.check(data, expected, *TRACK, bed=True, embedded=int(bare))
                    info = self.check(data, edited, *MOVIE, bed=True, embedded=int(bare))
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
