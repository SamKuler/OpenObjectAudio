# SPDX-License-Identifier: Apache-2.0
"""Compare TrueHD export and random access with an analytic SOFA dipole."""
import hashlib
import json
import math
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

from cli_tests import FloatWave
from truehd_c_api import high_band96
from truehd_fragmented import COVERED_RUNS, covered_movie96
from truehd_render_binaural import speaker_sweep

try:
    import netCDF4
    import numpy as np
except ModuleNotFoundError:
    netCDF4 = None


def dipole(path, rate):
    ratio = 2 if rate == 96000 else 1
    onset, length = 7 * ratio, 64 * ratio
    directions = np.array([(az, el, 1.) for el in (-60, -20, 20, 60) for az in range(0, 360, 45)])
    response = np.zeros((len(directions), 2, length))
    azimuth, elevation = np.radians(directions[:, :2]).T
    lateral = np.sin(azimuth) * np.cos(elevation)
    response[:, 0, onset] = 1 + 0.5 * lateral
    response[:, 1, onset] = 1 - 0.5 * lateral
    with netCDF4.Dataset(path, 'w', format='NETCDF4') as dataset:
        dataset.setncatts(dict(Conventions='SOFA', Version='1.0', SOFAConventions='SimpleFreeFieldHRIR',
                               SOFAConventionsVersion='1.0', APIName='netCDF4', APIVersion=netCDF4.__version__,
                               ApplicationName='OOA synthetic field', ApplicationVersion='1.0',
                               Title='Synthetic left-right dipole', DatabaseName='OOA test signals',
                               DataType='FIR', RoomType='free field', ListenerShortName='synthetic',
                               Organization='OpenObjectAudio', License='Apache-2.0',
                               References='Analytic omni and horizontal dipole impulses',
                               DateCreated='2026-01-01 00:00:00', DateModified='2026-01-01 00:00:00',
                               History='Generated from analytic amplitudes', AuthorContact='OpenObjectAudio',
                               Comment='Synthetic field for renderer tests', Origin='Analytic angles'))
        for name, size in dict(I=1, C=3, R=2, E=1, M=len(directions), N=length).items():
            dataset.createDimension(name, size)

        def field(name, axes, values, **attrs):
            variable = dataset.createVariable(name, 'f8', tuple(axes), fill_value=False)
            variable.setncatts(attrs)
            variable[:] = np.asarray(values, dtype='f8').reshape(variable.shape)

        meters = dict(Type='cartesian', Units='metre')
        field('ListenerPosition', 'IC', [0., 0., 0.], **meters)
        field('ReceiverPosition', 'RCI', [0., .09, 0., 0., -.09, 0.], **meters)
        field('SourcePosition', 'MC', directions, Type='spherical', Units='degree, degree, metre')
        field('EmitterPosition', 'ECI', [0., 0., 0.], **meters)
        field('ListenerUp', 'IC', [0., 0., 1.], **meters)
        field('ListenerView', 'IC', [1., 0., 0.], **meters)
        field('Data.IR', 'MRN', response)
        field('Data.SamplingRate', 'I', [rate], Units='hertz')
        field('Data.Delay', 'IR', [0., 0.])


class SofaTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.source = self.root / 'raw.thd'
        self.output = self.root / 'render.wav'
        self.bank = self.root / 'response.sofa'

    def run_cli(self, *args, reject=False):
        cmd = subprocess.run([CLI, *args], capture_output=True)
        if reject:
            self.assertIn(cmd.returncode, (1, 2), cmd.stderr)
        else:
            self.assertEqual(cmd.returncode, 0, cmd.stderr)
        return cmd.stdout

    def render(self, rate, *extra):
        self.run_cli('render', self.source, '--target', 'binaural', '--binaural-sofa', self.bank,
                     '--output', self.output, '--overwrite', *extra)
        meta = [json.loads(row) for row in Path(str(self.output) + '.jsonl').read_bytes().splitlines()]
        self.assertEqual(meta[0]['binaural_sofa_sha256'], hashlib.sha256(self.bank.read_bytes()).hexdigest())
        with FloatWave(self.output) as wave:
            self.assertEqual((wave.sample_rate, wave.channels, wave.frames),
                             (rate, 2, meta[-1]['exported_samples']))
            return wave.read(wave.frames), meta

    def check_high_band(self, pcm, bed):
        self.assertEqual(len(pcm), 8 * len(bed))
        scale = math.sqrt(12 / 13)
        signal = [0.] * 14 + [row[0] for row in bed[:-14]]
        for sample, (left, right) in zip(signal, struct.iter_unpack('<2f', pcm)):
            self.assertAlmostEqual(left, sample * scale * 1.25, delta=1e-6)
            self.assertAlmostEqual(right, sample * scale * .75, delta=1e-6)

    def test_stream_input(self):
        # The stream-tools CLI also ships without the file front end.
        self.assertTrue(json.loads(self.run_cli('capabilities'))['cli_truehd_sofa'])
        if netCDF4 is None:
            self.skipTest('requires netCDF4 to write synthetic SOFA files')
        dipole(self.bank, 96000)
        data, bed = high_band96()
        self.source.write_bytes(data)
        raw = self.root / 'stereo.f32le'
        self.run_cli('truehd', 'render', '--target', 'binaural', '--binaural-sofa', self.bank, self.source, raw)
        self.check_high_band(raw.read_bytes(), bed)

    def test_invalid_filter_leaves_output_intact(self):
        self.source.write_bytes(high_band96()[0])
        self.bank.write_bytes(b'invalid')
        self.output.write_bytes(b'original')
        self.run_cli('render', self.source, '--target', 'binaural', '--binaural-sofa', self.bank,
                     '--output', self.output, '--overwrite', reject=True)
        self.assertEqual(self.output.read_bytes(), b'original')

    @unittest.skipUnless(netCDF4, 'requires netCDF4 to write synthetic SOFA files')
    def test_96k_high_band(self):
        # At +30 degrees the two gains are (1 +/- 0.25) times the
        # normalisation for mean directional power 1 + .5**2/3.
        data, bed = high_band96()
        self.source.write_bytes(data)
        dipole(self.bank, 96000)
        pcm, meta = self.render(96000)
        self.assertEqual(meta[1]['delay_samples'], 255)
        self.check_high_band(pcm, bed)

        original = self.bank.read_bytes()
        self.run_cli('render', self.source, '--target', 'binaural', '--binaural-sofa', self.bank,
                     '--output', self.bank, '--overwrite', reject=True)
        self.assertEqual(self.bank.read_bytes(), original)
        self.source.write_bytes(speaker_sweep()[0])
        self.run_cli('render', self.source, '--target', 'binaural', '--binaural-sofa', self.bank,
                     '--output', self.output, '--overwrite', reject=True)
        dipole(self.bank, 48000)
        pcm, _ = self.render(48000)
        self.assertEqual(len(pcm), 8 * 21 * 40)

    @unittest.skipUnless(netCDF4, 'requires netCDF4 to write synthetic SOFA files')
    def test_edits_on_the_filter_clock(self):
        raw, movie = covered_movie96('pcm', repeat=True)
        poses = self.root / 'poses'
        poses.write_text('0 1 0 0 0\n1344 0.8 0 0 0.6\n', encoding='ascii')
        extra = ('--head-poses', poses, '--evolution-clock', 'pcm')
        ranges = self.root / 'ranges'
        ranges.write_text('704 82\n0 11\n247 29\n', encoding='ascii')
        for rate, delay, key in ((96000, 255, '5.1'), (48000, 295, 'binaural')):
            with self.subTest(rate=rate):
                dipole(self.bank, rate)
                self.source = self.root / 'input.thd'
                self.source.write_bytes(raw)
                linear, meta = self.render(rate, *extra)
                self.assertEqual(meta[0]['head_pose_origin'], 65521 if rate == 96000 else 65521 // 2)
                self.assertEqual(meta[0]['head_pose_rate'], rate)
                self.assertEqual(meta[1]['delay_samples'], delay)
                runs = COVERED_RUNS[key]
                expected = b''.join(bytes(8 * run) if isinstance(run, int)
                                    else linear[8 * run[0]:8 * run[1]] for run in runs)
                self.source = self.root / 'clip.mp4'
                self.source.write_bytes(movie)
                edited, _ = self.render(rate, *extra)
                self.assertEqual(edited, expected)
                output = self.root / f'ear-{rate}.f32le'
                options = ('--target', 'binaural', '--binaural-sofa', self.bank, *extra)
                if rate == 48000:
                    options += ('--binaural-96k',)
                self.run_cli('truehd', 'render', *options, self.source, output)
                self.assertEqual(output.read_bytes(), expected)
                output.unlink()
                self.run_cli('truehd', 'seek', *options, '--ranges', ranges, self.source, output)
                self.assertEqual(output.read_bytes(), expected[8*704:8*786] + expected[:8*11] + expected[8*247:8*276])


if __name__ == '__main__':
    CLI = sys.argv.pop(1)
    unittest.main()
