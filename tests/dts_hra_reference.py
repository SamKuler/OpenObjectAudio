# SPDX-License-Identifier: Apache-2.0
"""Exercise HRA coverage and reference matching on controlled subband pulses."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

from dts_corpus import ALIASES
from dts_xxch_reference_extensions import unit
from fixtures.dts_hd_file import aupr, programmes
from streams_oracle import worker
from verify_audio_tests import verify_audio, write_wave


VERIFY = Path(__file__).resolve().parents[1] / 'tools' / 'verify_dts_hra.py'


class HraReference(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        root = Path(work.name)
        self.prefix = root / 'test'
        self.raw = root / 'test.dts'
        self.wrapped = root / 'test.dtshd'
        packets = []
        # Same component mask throughout. The front XBR contribution is in
        # preroll or in an AU with SUMF clear. Only the surround pair qualifies.
        for i, channels in enumerate(((1,), (), (0,), (3,), (1, 3))):
            data = bytearray(unit(i, 7, 'xbr+x96', 48000, external=True, es=False, xbr_channels=channels))
            data[12] |= 0x30 if i < 4 else 0x10
            packets.append(data)
        stream = b''.join(packets)
        self.raw.write_bytes(stream)
        title = aupr(0, 5, 96000, 1024, 1024, 4096, groups=0x84b)
        self.wrapped.write_bytes(programmes(stream, [title])[0])

        # Local PCM is a control for the comparator only. The fixture above
        # supplies independent expectations for the actual layer masks.
        decoded, meta = worker(STREAMS, 'dts-hra', stream, 'decode')
        pcm = verify_audio.floats(decoded)[1024*8:]
        self.planes = {role: pcm[i::8] for i, role in enumerate(meta['speakers'])}
        for role, samples in self.planes.items():
            write_wave(root / f'test_{ALIASES.get(role, role)}.wav', 96000, [samples])

    def run_check(self, path, pair, *options):
        command = [sys.executable, '-B', VERIFY, 'check', STREAMS, path, self.prefix,
                   '--source', 'synthetic controls', '--reference-kind', 'self-test',
                   '--require', 'xxch', 'x96', 'xbr', pair, '--min-snr-db', '80', *options]
        return subprocess.run(command, capture_output=True)

    def verify(self, path, pair, *options):
        result = self.run_check(path, pair, *options)
        self.assertTrue(result.stdout, result.stderr)
        report = json.loads(result.stdout)
        self.assertEqual(result.returncode, 0 if report['passed'] else 1)
        return report

    def test_layer_activity_on_the_flagged_pair(self):
        valid = self.verify(self.wrapped, 'sums')
        self.assertTrue(valid['passed'])
        self.assertEqual((valid['sample_rate'], valid['delay'], valid['samples']), (96000, 1024, 4096))
        self.assertEqual(valid['coverage']['matching_aus'], [3, 4])
        masks = valid['coverage']['activity_masks']
        self.assertEqual([row['xbr'] for row in masks], [2, 0, 1, 0x200, 0x202])
        self.assertTrue(all(row['x96'] == 0x787 and row['xxch'] == 0x180 for row in masks))
        missing = self.verify(self.wrapped, 'sumf')
        self.assertFalse(missing['passed'])
        self.assertEqual(missing['coverage']['matching_aus'], [])
        self.assertTrue(all(row['exact'] for row in missing['channels'].values()))

    def test_reference_layout_and_clock(self):
        # A matched subset of the expected speakers must not pass by itself.
        extra = self.prefix.with_name('test_Cs.wav')
        write_wave(extra, 96000, [self.planes['FC']])
        self.assertEqual(self.run_check(self.wrapped, 'sums').returncode, 1)
        extra.unlink()
        write_wave(self.prefix.with_name('test_C.wav'), 48000, [self.planes['FC']])
        self.assertEqual(self.run_check(self.wrapped, 'sums').returncode, 1)

    def test_raw_delay_and_channel_identity(self):
        self.assertTrue(self.verify(self.raw, 'sums', '--delay', '1024')['passed'])
        self.assertFalse(self.verify(self.raw, 'sums', '--delay', '1023')['passed'])
        write_wave(self.prefix.with_name('test_Lss.wav'), 96000, [self.planes['Lsr']])
        report = self.verify(self.wrapped, 'sums')
        self.assertFalse(report['passed'])
        self.assertEqual([k for k, v in report['channels'].items() if not v['passed']], ['Lss'])


if __name__ == '__main__':
    STREAMS = Path(sys.argv.pop(1))
    unittest.main()
