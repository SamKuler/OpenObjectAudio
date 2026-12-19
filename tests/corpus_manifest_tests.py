#!/usr/bin/env python3
"""Exercise corpus manifests with actual temporary files and CLI exit codes."""
import hashlib
import importlib.util
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

TOOL = Path(__file__).resolve().parents[1] / 'tools' / 'corpus_manifest.py'
spec = importlib.util.spec_from_file_location('corpus_manifest', TOOL)
manifest = importlib.util.module_from_spec(spec)
spec.loader.exec_module(manifest)


class CorpusManifestTests(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory()
        self.addCleanup(self.directory.cleanup)
        self.root = Path(self.directory.name)
        self.file = self.root / 'signal.bin'
        self.payload = bytes(range(256)) * 8193
        self.file.write_bytes(self.payload)
        self.document = {'schema_version': 1, 'assets': [{
            'id': 'synthetic-bytes', 'path': self.file.name,
            'source': 'urn:openobjectaudio:test:synthetic-bytes',
            'license': 'CC0-1.0', 'terms': 'https://creativecommons.org/publicdomain/zero/1.0/',
            'redistribution': 'permitted', 'size_bytes': len(self.payload),
            'sha256': hashlib.sha256(self.payload).hexdigest(),
            'purposes': ['integrity-tool-test'],
        }]}

    def cli(self, *arguments):
        return subprocess.run([sys.executable, str(TOOL), *arguments], capture_output=True, text=True)

    def test_record_then_verify_real_multichunk_file(self):
        result = self.cli('record', str(self.file), '--root', str(self.root), '--id', 'recorded',
                          '--source', 'urn:openobjectaudio:test:synthetic-bytes', '--license', 'CC0-1.0',
                          '--terms', 'https://creativecommons.org/publicdomain/zero/1.0/',
                          '--redistribution', 'permitted', '--purpose', 'integrity-tool-test')
        self.assertEqual(result.returncode, 0, result.stderr)
        document = json.loads(result.stdout)
        self.assertEqual(document['assets'][0]['sha256'], hashlib.sha256(self.payload).hexdigest())
        self.assertTrue(manifest.verify(document, self.root)['ok'])
        self.assertEqual(document['assets'][0]['path'], self.file.name)

    def test_same_length_mutation_reports_hash_mismatch(self):
        self.file.write_bytes(b'!' + self.payload[1:])
        report = manifest.verify(self.document, self.root)
        self.assertFalse(report['ok'])
        mismatch = report['assets'][0]['mismatches']
        self.assertEqual(set(mismatch), {'sha256'})
        self.assertEqual(mismatch['sha256']['actual'], hashlib.sha256(self.file.read_bytes()).hexdigest())

    def test_truncation_and_missing_file_are_distinct(self):
        self.file.write_bytes(self.payload[:-1])
        report = manifest.verify(self.document, self.root)
        self.assertEqual(report['assets'][0]['mismatches']['size_bytes']['actual'], len(self.payload) - 1)
        self.file.unlink()
        self.assertEqual(manifest.verify(self.document, self.root)['assets'][0]['status'], 'missing')

    def test_verify_cli_fails_for_changed_bytes(self):
        path = self.root / 'manifest.json'
        path.write_text(json.dumps(self.document))
        self.assertEqual(self.cli('verify', str(path), '--root', str(self.root)).returncode, 0)
        self.file.write_bytes(b'changed')
        result = self.cli('verify', str(path), '--root', str(self.root))
        self.assertEqual(result.returncode, 1)
        self.assertFalse(json.loads(result.stdout)['ok'])

    def test_required_provenance_and_unique_ids(self):
        self.document['assets'][0].pop('license')
        with self.assertRaises(manifest.ManifestError):
            manifest.verify(self.document, self.root)
        self.document['assets'][0]['license'] = 'unknown'
        self.document['assets'].append(self.document['assets'][0].copy())
        with self.assertRaises(manifest.ManifestError):
            manifest.verify(self.document, self.root)

    def test_capture_records_tool_track_layout_delay_and_gain(self):
        result = self.cli('record', str(self.file), '--root', str(self.root), '--id', 'captured',
                          '--source', 'urn:openobjectaudio:test:synthetic-bytes', '--license', 'CC0-1.0',
                          '--terms', 'https://creativecommons.org/publicdomain/zero/1.0/',
                          '--redistribution', 'permitted', '--purpose', 'reference',
                          '--tool', 'synthetic 1.0', '--track', '1', '--layout', '7.1.4',
                          '--delay-frames', '512', '--gain-db', '-3.5')
        self.assertEqual(result.returncode, 0, result.stderr)
        asset, = json.loads(result.stdout)['assets']
        self.assertEqual(asset['capture'], {'tool': 'synthetic 1.0', 'track': 1, 'layout': '7.1.4',
                                            'delay_frames': 512, 'gain_db': -3.5})
        self.assertTrue(manifest.verify({'schema_version': 1, 'assets': [asset]}, self.root)['ok'])
        # Without capture flags no capture object is written.
        self.assertNotIn('capture', self.document['assets'][0])
        bad = [{}, [], {'tool': ''}, {'track': -1}, {'track': 1.0}, {'track': True}, {'delay_frames': '0'},
               {'gain_db': float('nan')}, {'gain_db': False}, {'layout': 3}, {'encoder': 'x'}]
        for capture in bad:
            self.document['assets'][0]['capture'] = capture
            with self.subTest(capture=capture), self.assertRaises(manifest.ManifestError):
                manifest.verify(self.document, self.root)
        self.document['assets'][0]['capture'] = {'delay_frames': -64, 'gain_db': 0}
        self.assertTrue(manifest.verify(self.document, self.root)['ok'])

    def test_root_escape_is_rejected_before_reading(self):
        self.document['assets'][0]['path'] = '../outside.bin'
        with self.assertRaises(manifest.ManifestError):
            manifest.verify(self.document, self.root)
        self.document['assets'][0]['path'] = str(self.file)
        with self.assertRaises(manifest.ManifestError):
            manifest.verify(self.document, self.root)

    def test_unknown_rights_remain_unknown_and_json_errors_are_reported(self):
        self.document['assets'][0]['redistribution'] = 'unknown'
        self.assertTrue(manifest.verify(self.document, self.root)['ok'])
        self.assertEqual(self.document['assets'][0]['redistribution'], 'unknown')
        path = self.root / 'invalid.json'
        path.write_text('{')
        result = self.cli('verify', str(path), '--root', str(self.root))
        self.assertEqual(result.returncode, 2)
        self.assertFalse(json.loads(result.stderr)['ok'])


if __name__ == '__main__':
    unittest.main()
