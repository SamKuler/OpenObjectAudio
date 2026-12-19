# SPDX-License-Identifier: Apache-2.0
"""ExSS chains whose layers omit static fields, TS 102 114 Table 7-2.

With bStaticFieldsPresent = 0 a substream carries one programme and one asset,
and the removed directory comes from the last declaration of the same ExSS
index. The standalone XLL fixtures already omit the ExSS 0 directory after
their first AU. The upper layer here is written once with every static field
and once in the legal omitted form. Both inputs must yield the same PCM,
programme masks and source offsets.
"""
import argparse
import json
from pathlib import Path
from struct import pack
import subprocess
import sys
import tempfile
import unittest

from dts_exss_chain import substream
from dts_hd_mp4_cli import hd
from fixtures.dts_embedded import omit_static
from fixtures.dts_mix import Direct


def units(path):
    data, result = path.read_bytes(), []
    while data:
        size = ((int.from_bytes(data[6:9], 'big') >> 5) & 0xffff) + 1
        result.append(data[:size])
        data = data[size:]
    return result


def static(layer):
    return bool(layer[8] & 0x10)  # Bit 67 of a short header.


class Inheritance(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.root = Path(tmp.name)
        subprocess.run([args.fixture, cls.root], check=True, capture_output=True)
        cls.cores = hd(cls.root / 'core-varying.dts', repeat=3).samples
        # ExSS 0 re-declares its directory in AU 4 of the switch stream.
        cls.switch = units(cls.root / 'xll-switch.dts')
        cls.delay = units(cls.root / 'xll-delay.dts')
        assert [static(u) for u in cls.switch] == [True, True, False, False, True, False, False, False]
        assert [static(u) for u in cls.delay] == [True, False, False]

    def upper(self, i, *, layouts=(2,), programmes=((1, 0),)):
        """ExSS 1 with one Core asset outside the selected programme 0."""
        core = self.cores[i % len(self.cores)]
        return substream((core,), (Direct(61),), *programmes, layouts=layouts)

    def chains(self, base, declared=(0,), variants=None):
        """Complete and omitted upper directories over the same ExSS 0 AUs."""
        layers = [self.upper(i, **(variants or {}).get(i, {})) for i in range(len(base))]
        full = [u + layer for u, layer in zip(base, layers)]
        omitted = [u + (layer if i in declared else omit_static(layer))
                   for i, (u, layer) in enumerate(zip(base, layers))]
        return full, omitted

    def run_tool(self, *argv, reject=False):
        result = subprocess.run([args.streams, *map(str, argv)], capture_output=True, text=True, timeout=30)
        if reject:
            self.assertEqual(result.returncode, 1, result.stderr)
            head, _, message = result.stderr.partition(':')
            self.assertTrue(head.startswith('byte '), result.stderr)
            return int(head[5:]), message.strip()
        self.assertEqual(result.returncode, 0, result.stderr)
        return [json.loads(line) for line in result.stdout.splitlines()]

    def decode(self, data, *opts, reject=False):
        src, out = self.root / 'in.dts', self.root / 'out.f32'
        src.write_bytes(b''.join(data))
        out.unlink(missing_ok=True)
        result = self.run_tool('decode', 'dts-xll', src, out, *opts, reject=reject)
        if reject:
            self.assertFalse(out.exists())
            return result
        report, = result
        return report, out.read_bytes()

    def inspect(self, data, reject=False):
        src = self.root / 'inspect.dts'
        src.write_bytes(b''.join(data))
        return self.run_tool('inspect', 'dts', src, reject=reject)

    def test_pcm_masks_and_directory(self):
        for name, base in (('delay', self.delay), ('switch', self.switch)):
            with self.subTest(stream=name):
                _, reference = self.decode(base)
                self.assertTrue(any(reference))
                full, omitted = self.chains(base)
                reports = []
                for data in (full, omitted):
                    report, pcm = self.decode(data, '--presentation', '0')
                    self.assertTrue(pcm == reference)
                    reports.append(report)
                self.assertEqual(reports[0], reports[1])
                self.assertEqual((reports[0]['presentation'], reports[0]['asset_index']), (0, 0))
                # The directory read with inheritance matches the declared
                # one, apart from the sizes and offsets of shorter headers.
                records = [self.inspect(data) for data in (full, omitted)]
                sizes = ('offset', 'exss_bytes', 'bytes', 'exss_inherited_static')
                for a, b in zip(*records):
                    self.assertEqual({k: v for k, v in a.items() if k not in sizes},
                                     {k: v for k, v in b.items() if k not in sizes})
                self.assertEqual([r['offset'] for r in records[1]],
                                 [sum(map(len, omitted[:i])) for i in range(len(omitted))])
                self.assertEqual([r.get('exss_inherited_static', False) for r in records[0]],
                                 [not static(u) for u in base])
                self.assertEqual([r.get('exss_inherited_static', False) for r in records[1]],
                                 [i > 0 for i in range(len(base))])
                self.assertEqual({p['asset_mask'] for r in records[1] for p in r['presentations']}, {1})

    def test_layered_update(self):
        # ExSS 1 re-declares a second mixing layout in AU 2 and AU 5. Later
        # omitted AUs read their per-output scales with the newer layout.
        wide = dict(layouts=(2, 15))
        full, omitted = self.chains(self.switch, declared=(0, 2, 5), variants={i: wide for i in range(2, 5)})
        _, reference = self.decode(self.switch)
        for data in (full, omitted):
            _, pcm = self.decode(data, '--presentation', '0')
            self.assertTrue(pcm == reference)
        layouts = [r['mix_output_masks'] for r in self.inspect(omitted)]
        self.assertEqual(layouts, [[2], [2], [2, 15], [2, 15], [2, 15], [2], [2], [2]])
        self.assertEqual(layouts, [r['mix_output_masks'] for r in self.inspect(full)])
        # Every descriptor field after the per-output scales reads the same.
        sizes = ('offset', 'exss_bytes', 'bytes', 'exss_inherited_static')
        for a, b in zip(self.inspect(full), self.inspect(omitted)):
            self.assertEqual({k: v for k, v in a.items() if k not in sizes},
                             {k: v for k, v in b.items() if k not in sizes})

    def test_preroll_and_jump(self):
        full, omitted = self.chains(self.switch, declared=(0, 4))
        _, reference = self.decode(self.switch, '--preroll', '1')
        for data in (full, omitted):
            _, pcm = self.decode(data, '--presentation', '0', '--preroll', '1')
            self.assertTrue(pcm == reference)
        # A read can begin where every layer declares its directory again.
        _, tail = self.decode(self.switch[4:])
        _, pcm = self.decode(omitted[4:], '--presentation', '0')
        self.assertTrue(pcm == tail)
        # A read that starts at an omitted layer has no reliable predecessor.
        for start in (1, 5):
            at, message = self.decode(omitted[start:], '--presentation', '0', reject=True)
            # AU 1 declares ExSS 0 again, so ExSS 1 is the first omitted layer.
            first = len(self.switch[start]) if static(self.switch[start]) else 0
            self.assertEqual((at, message), (first, 'dts_exss_chain_missing_static_fields'))
        # ExSS 0 declares at AU 4 but ExSS 1 does not.
        at, message = self.decode(self.chains(self.switch)[1][4:], '--presentation', '0', reject=True)
        self.assertEqual((at, message), (len(self.switch[4]), 'dts_exss_chain_missing_static_fields'))

    def test_unsupported_and_mismatched(self):
        base = self.delay
        _, omitted = self.chains(base)
        # A directory with three programmes cannot be omitted, since an
        # omitted layer has a single programme and asset.
        three = ((1, 0), (1, 1), (0, 1))
        declared = base[0] + self.upper(0, programmes=three)
        later = base[1] + omit_static(self.upper(1, programmes=three))
        at, message = self.decode([declared, later], '--presentation', '0', reject=True)
        self.assertEqual((at, message), (len(declared) + len(base[1]), 'unsupported_dts_exss_inherited_layout'))
        # The omitted descriptor must keep the declared asset ID.
        moved = base[1] + omit_static(self.upper(1), asset_index=1)
        at, message = self.decode([omitted[0], moved], '--presentation', '0', reject=True)
        self.assertEqual((at, message), (len(omitted[0]) + len(base[1]), 'dts_exss_inherited_asset_mismatch'))
        at, message = self.inspect([omitted[0], moved], reject=True)
        self.assertEqual(message, 'dts_exss_inherited_asset_mismatch')

    def test_host_clone_and_reset(self):
        if not args.library:
            self.skipTest('requires Python host')
        library = ooa.Library(args.library)
        _, omitted = self.chains(self.switch, declared=(0, 4))
        _, reference = self.decode(self.switch)
        opts = dict(presentation='native_xll_v1', exss_presentation=0, source_byte_offset=37)

        def pushed(reader, data):
            view = memoryview(data)
            while True:
                used, frame = reader.push(view)
                view = view[used:]
                if frame is None:
                    break
                yield frame
            self.assertFalse(view)

        def collect(frames, first=0):
            pcm, offsets = bytearray(), []
            for frame in frames:
                with frame:
                    info, meta, scene = frame.info(), frame.dts_info(), frame.copy()
                    offsets.append((info.access_unit, info.source_byte_offset))
                    self.assertEqual((meta.exss_presentation, meta.exss_asset), (0, 0))
                    for row in zip(*scene.planes):
                        pcm.extend(pack(f'<{len(row)}f', *row))
            return bytes(pcm), offsets

        stream = b''.join(omitted)
        starts = [37 + sum(map(len, omitted[:i])) for i in range(len(omitted))]
        with library.dts_reader(**opts) as reader:
            pcm, offsets = collect(reader.decode([stream]))
        self.assertTrue(pcm == reference)
        self.assertEqual(offsets, list(enumerate(starts)))

        # Snapshot after AU 1 and inside AU 2. The copy keeps the declared
        # directory that AU 2 and AU 3 inherit.
        cut = sum(map(len, omitted[:2])) + len(self.switch[2]) + 3
        with library.dts_reader(**opts) as reader:
            head, _ = collect(pushed(reader, stream[:cut]))
            clone = reader.clone(7)
        with clone:
            tail, offsets = collect(clone.decode(stream[i:i + 997] for i in range(cut, len(stream), 997)))
        self.assertTrue(head + tail == reference)
        self.assertEqual(offsets[-1], (7, starts[7]))

        # Snapshot right after AU 1 is delivered, while the reader keeps it.
        with library.dts_reader(**opts) as reader:
            view, head = memoryview(stream), b''
            for _ in range(2):
                frame = None
                while frame is None:
                    used, frame = reader.push(view)
                    view = view[used:]
                head += collect([frame])[0]
            clone = reader.clone(9)
            rest = bytes(view)
        with clone:
            tail, offsets = collect(clone.decode([rest]))
        self.assertTrue(head + tail == reference)
        self.assertEqual(offsets[0], (2, starts[2]))

        with library.dts_reader(**opts) as reader:
            pcm, _ = collect(pushed(reader, b''.join(omitted[:3])))
            # A reset forgets the directories. AU 4 declares both layers.
            reader.reset(source_byte_offset=starts[4])
            pcm, offsets = collect(reader.decode([b''.join(omitted[4:])]))
            _, tail = self.decode(self.switch[4:])
            self.assertTrue(pcm == tail)
            self.assertEqual(offsets[0], (0, starts[4]))
            reader.reset()
            with self.assertRaises(ooa.Error):
                for frame in reader.decode([b''.join(omitted[5:])]):
                    frame.release()


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('streams', type=Path)
    parser.add_argument('fixture', type=Path)
    parser.add_argument('--library', type=Path)
    parser.add_argument('--python-dir', type=Path)
    args = parser.parse_args()
    if args.library:
        from python_wrapper_tests import preload_sanitizer
        preload_sanitizer(str(args.library))
        sys.path.insert(0, str(args.python_dir))
        import ooa
    unittest.main(argv=['dts_exss_inheritance'])
