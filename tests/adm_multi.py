# SPDX-License-Identifier: Apache-2.0
"""Synchronous S-ADM file and float32 inputs through the installed Python wrapper."""
import argparse
from array import array
import ctypes
import gc
import io
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch
from xml.etree import ElementTree

from fixtures.adm_multi import documents, sample, waves
from fixtures.adm_sxml import wave


LEFT, RIGHT = "TP_0001", "TP_0002"
EPOCH = (1 << 48) + 7


def samples(track, start, count):
    return array("f", (sample(track, i) for i in range(start, start + count)))


class NegotiationTests(unittest.TestCase):
    def unavailable(self, lib):
        self.assertFalse(lib.can_read_adm_multi_transport())
        self.assertFalse(lib.capability_report()["adm_multi_transport"])
        source = io.BytesIO(b"untouched")
        with self.assertRaises(ooa.CapabilityError) as error:
            lib.adm_multi_reader({LEFT: source, RIGHT: b""})
        self.assertEqual((error.exception.feature, source.tell()), ("adm_multi_transport", 0))
        with self.assertRaises(ooa.CapabilityError) as error:
            lib.adm_serial_reader(sample_rate=48000, transports={LEFT: 1, RIGHT: 1})
        self.assertEqual(error.exception.feature, "adm_multi_transport")

    def test_capability_and_legacy_input(self):
        if library.abi >= (1, 53) and library.capabilities()["adm_read"]:
            self.assertTrue(library.can_read_adm_multi_transport())
            self.assertTrue(library.capability_report()["adm_multi_transport"])
        else:
            self.unavailable(library)
        if library.can_read_adm_sxml():
            with library.adm_reader(wave()) as reader:
                binding, = reader.metadata.bindings
                self.assertEqual((reader.metadata.transport_id, binding.transport_id, binding.transport_track),
                                 (LEFT if library.abi >= (1, 52) else None, None, None))
                self.assertEqual(reader.read(3).plane(binding.signal_id), samples(2, 0, 3))

    def test_short_tables_and_older_minor_preserve_single_source(self):
        if not library.can_read_adm_multi_transport():
            self.skipTest("requires enabled multi-transport ABI")
        entry = library._dll.ooa_get_api
        last = ooa.Table.adm_serial_read_multi
        for minor, size in ((52, ctypes.sizeof(ooa.Table)), (53, ooa.Table.adm_reader_open_multi.offset),
                            (53, last.offset + last.size - 1)):
            def prefix(major, minimum, capacity, out):
                status = entry(major, minimum, min(capacity, size), out)
                ctypes.cast(out, ctypes.POINTER(ooa.Table)).contents.abi_minor = minor
                return status

            with self.subTest(minor=minor, size=size), patch.object(ctypes, "CDLL") as load:
                load.return_value.ooa_get_api = prefix
                short = ooa.Library(library.path)
                self.unavailable(short)
                with short.adm_reader(wave(), transport_id=LEFT) as reader:
                    self.assertEqual(reader.read(2).planes[0], samples(2, 0, 2))


class MultiTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if not library.can_read_adm_multi_transport():
            raise unittest.SkipTest("requires enabled multi-transport ABI")

    def check_scene(self, frame, metadata, start, count, epoch, *, second=1, reversed_layout=False):
        self.assertEqual((frame.start_sample, frame.sample_count, frame.epoch, frame.sample_rate),
                         (start, count, epoch, 48000))
        self.assertEqual((metadata.channels, metadata.selected_programme, metadata.transport_id),
                         (1 + second, "APR_1001", None))
        by_uid = {b.track_uid: b for b in metadata.bindings}
        self.assertEqual(len(by_uid), 2)
        elements = {element.id: element.signal_ids for element in frame.elements}
        global_tracks = (second + 1, second) if reversed_layout else (1, second + 1)
        for n, (identifier, local, physical) in enumerate(zip((LEFT, RIGHT), (1, second), global_tracks), 1):
            binding = by_uid[f"ATU_{n:08X}"]
            self.assertEqual((binding.transport_id, binding.transport_track, binding.physical_track),
                             (identifier, local, physical))
            self.assertEqual(elements[binding.element_id], (binding.signal_id,))
            self.assertEqual(frame.plane(binding.signal_id), samples(n, start, count))

    def test_seek_mutable_snapshot_and_lifetime(self):
        for bits, second, divided in ((16, 1, False), (24, 2, True), (32, 1, True)):
            compressed = divided and args.gzip
            main, extra, _ = waves(bits, compressed=compressed, divided=divided, second_track=second)
            with self.subTest(bits=bits), tempfile.TemporaryDirectory() as directory:
                path = Path(directory) / "main.wav"
                path.write_bytes(main)
                mutable = bytearray(extra)
                with library.adm_multi_reader({LEFT: path, RIGHT: mutable}, programme="APR_1001", epoch=EPOCH) as reader:
                    mutable.clear()
                    gc.collect()
                    first = reader.metadata
                    self.assertEqual((first.xml_compressed, first.serial_documents, first.readable_frames),
                                     (compressed, 3 + divided, 144))
                    frame = reader.read(9)
                    for epoch, start in enumerate((53, 47, 135, 0, 95), EPOCH + 1):
                        reader.seek(start)
                        current = reader.current_metadata
                        self.assertEqual((reader.position, current.serial_document), (start, 1 + divided + start // 48))
                        self.check_scene(reader.read(), current, start, 48 - start % 48, epoch, second=second)
                    reader.seek(144)
                    self.assertIsNone(reader.read())
                reader.close()
                self.check_scene(frame, first, 0, 9, EPOCH, second=second)
                with self.assertRaises(ooa.ClosedError):
                    reader.read()

    def test_file_errors_and_owned_file_cleanup(self):
        main, extra, _ = waves()
        owned = io.BytesIO(main)
        with patch("builtins.open", return_value=owned), self.assertRaises(TypeError):
            library.adm_multi_reader({LEFT: "main.wav", RIGHT: object()})
        self.assertTrue(owned.closed)
        for invalid in ({"second_rate": 44100}, {"second_frames": 143}, {"second_bits": 16}):
            _, bad, _ = waves(**invalid)
            with self.subTest(invalid=invalid), self.assertRaises(ooa.Error) as error:
                library.adm_multi_reader({LEFT: main, RIGHT: bad})
            self.assertEqual((error.exception.status_name, error.exception.diagnostic["stage"]), ("corrupt", "container"))
        with self.assertRaises(ooa.Error) as error:
            library.adm_multi_reader({LEFT: main, RIGHT: extra}, programme="APR_10FF")
        self.assertEqual(error.exception.status_name, "not_found")

    def test_transport_id_case_preserves_bindings_on_new_full_frame(self):
        def lower_final_id(xml):
            return xml.replace(b"TP_0001", b"tp_0001") if b"FF_00000003" in xml else xml

        main, extra, _ = waves(edit_xml=lower_final_id)
        with library.adm_multi_reader({LEFT: main, RIGHT.lower(): extra}) as reader:
            reader.seek(96)
            self.assertEqual(reader.current_metadata.bindings, reader.metadata.bindings)
            self.check_scene(reader.read(), reader.current_metadata, 96, 48, 1)

    def test_complementary_choice_selects_the_corresponding_source(self):
        def pair(xml):
            root = ElementTree.fromstring(xml)
            first = root.find(".//audioObject[@audioObjectID='AO_1001']")
            if first is not None:
                ElementTree.SubElement(first, "audioComplementaryObjectIDRef").text = "AO_1002"
            return ElementTree.tostring(root)

        main, extra, _ = waves(edit_xml=pair)
        sources = {LEFT: main, RIGHT: extra}
        for track, selected in ((1, ()), (2, ("AO_1002",))):
            with library.adm_multi_reader(sources, complementary_objects=selected) as reader:
                reader.seek(79)
                binding, = reader.current_metadata.bindings
                self.assertEqual(binding.transport_id, (LEFT, RIGHT)[track - 1])
                self.assertEqual(reader.read(5).plane(binding.signal_id), samples(track, 79, 5))
        for options in ({"programme": "APR_1001\0x"}, {"complementary_objects": ("AO_1002\0x",)}):
            with self.assertRaises(ValueError):
                library.adm_multi_reader(sources, **options)

    def test_callback_error_is_chained_and_position_is_retryable(self):
        main, extra, _ = waves()
        companion = io.BytesIO(extra)
        sources = {LEFT: main, RIGHT: companion}
        failure = OSError("companion offline")
        with patch.object(companion, "read", side_effect=failure), self.assertRaises(ooa.Error) as error:
            library.adm_multi_reader(sources)
        self.assertIs(error.exception.__cause__, failure)
        with library.adm_multi_reader(sources) as reader:
            reader.read()
            with patch.object(companion, "read", side_effect=failure), self.assertRaises(ooa.Error) as error:
                reader.read()
            self.assertIs(error.exception.__cause__, failure)
            self.assertEqual((error.exception.status_name, error.exception.diagnostic["byte"]),
                             ("io_error", extra.index(b"data") + 8 + 48 * 3))
            self.assertEqual((reader.position, reader.current_metadata), (48, reader.metadata))
            self.check_scene(reader.read(), reader.current_metadata, 48, 48, 0)
            with self.assertRaises(ooa.Error) as error:
                reader.seek(145)
            self.assertIsNone(error.exception.__cause__)
        self.assertFalse(companion.closed)

    def test_live_divided_inherited_mapping_and_shortest_block(self):
        # Configure the stereo companion first and pass blocks in the opposite order.
        layout = {RIGHT.lower(): 2, LEFT: 1}
        with library.adm_serial_reader(sample_rate=48000, transports=layout, epoch=EPOCH) as reader:
            layout.clear()
            for size, xml in documents(divided=True, second_track=2):
                packet = reader.push(xml)
                self.assertEqual(packet.header.transport_tracks, packet.header.chunk == 1)
                if not size:
                    self.assertEqual((packet.status, reader.remaining), ("partial", 0))
                    continue
                start = packet.header.start_sample
                meta = reader.metadata
                self.assertEqual(meta.xml_carrier, "serial")
                left = memoryview(samples(1, start, size)).toreadonly()
                stereo = array("f", (x for i in range(start, start + size) for x in (0.125, sample(2, i))))
                right = memoryview(bytearray(b"x" + stereo.tobytes()))[1:].cast("f")
                for offset, end, limit, count in ((0, 7, 41, 7), (7, size, 13, 13), (20, size, 96, 28)):
                    blocks = {LEFT.lower(): left[offset:], RIGHT: right[2 * offset:2 * end]}
                    frame = reader.read_multi(blocks, epoch=packet.epoch, start_sample=start + offset, max_frames=limit)
                    self.check_scene(frame, meta, start + offset, count, EPOCH, second=2, reversed_layout=True)
                    self.assertEqual(reader.remaining, size - offset - count)
                self.assertIsNone(reader.read_multi(blocks, start_sample=start + size, epoch=packet.epoch))
            reader.reset()
            self.assertEqual((reader.remaining, reader.metadata), (0, None))
        with self.assertRaises(ooa.ClosedError):
            reader.read_multi(blocks, epoch=0, start_sample=0)

    def test_scheduled_chunk_loss_and_transport_change(self):
        static, first, second, third = (ElementTree.fromstring(xml) for _, xml in documents(divided=True))
        static.find("frameHeader/frameFormat").set("countToSameChunk", "1")
        # The static update is lost at sample 48. Its dynamic chunk announces
        # a new right-hand track. The next static update carries no mapping.
        changed = ElementTree.fromstring(documents(divided=True, second_track=2)[0][1])
        second.find("frameHeader").extend(changed.findall("frameHeader/transportTrackFormat"))
        replacement = changed.find("frameHeader")
        for entry in replacement.findall("transportTrackFormat"):
            replacement.remove(entry)
        replacement.find("frameFormat").set("frameFormatID", "FF_00000003_01")
        replacement.find("frameFormat").set("start", third.find("frameHeader/frameFormat").get("start"))

        steps = ((0, (static, first), "presented", 1), (48, (second,), "waiting", None),
                 (96, (changed, third), "resynchronised", 2))
        with library.adm_serial_reader(sample_rate=48000, transports={LEFT: 1, RIGHT: 2}, epoch=EPOCH) as reader:
            for start, parts, status, track in steps:
                for part in parts:
                    packet = reader.push(ElementTree.tostring(part))
                epoch = EPOCH if start == 0 else EPOCH + 1
                self.assertEqual((packet.status, packet.epoch), (status, epoch))
                right = array("f", [0.125] * 96)
                if track:
                    right[track - 1::2] = samples(2, start, 48)
                data = {LEFT: samples(1, start, 48), RIGHT: right}
                frame = reader.read_multi(data, start_sample=start, epoch=epoch)
                if not track:
                    self.assertEqual((frame.start_sample, frame.sample_count, frame.planes, reader.metadata),
                                     (48, 48, (), None))
                else:
                    binding, = (b for b in reader.metadata.bindings if b.transport_id == RIGHT)
                    self.assertEqual(binding.transport_track, track)
                    self.assertEqual(frame.plane(binding.signal_id), samples(2, start, 48))

    def test_live_scene_boundary(self):
        _, xml = documents()[0]
        xml = xml.replace(b'audioProgrammeName="Pair"', b'audioProgrammeName="Pair" end="00:00:00.00050"')
        with library.adm_serial_reader(sample_rate=48000, channels=2, transports={LEFT: 1, RIGHT: 1}) as reader:
            reader.push(xml)
            data = {LEFT: samples(1, 0, 48), RIGHT: samples(2, 0, 48)}
            self.check_scene(reader.read_multi(data, start_sample=0, epoch=0), reader.metadata, 0, 24, 0)
            tail = reader.read_multi({k: v[24:] for k, v in data.items()}, start_sample=24, epoch=0)
            self.assertEqual((tail.start_sample, tail.sample_count, tail.planes, reader.remaining), (24, 24, (), 0))

    def test_reset_drops_partial_interval_and_waits_for_full_frame(self):
        first, middle, last = (xml for _, xml in documents())
        with library.adm_serial_reader(sample_rate=48000, transports={LEFT: 1, RIGHT: 1}, epoch=EPOCH) as reader:
            reader.push(first)
            data = {LEFT: samples(1, 0, 9), RIGHT: samples(2, 0, 9)}
            reader.read_multi(data, start_sample=0, epoch=EPOCH)
            reader.reset()
            waiting = reader.push(middle)
            self.assertEqual((waiting.status, waiting.epoch, reader.metadata), ("waiting", EPOCH + 1, None))
            data = {LEFT: samples(1, 48, 48), RIGHT: samples(2, 48, 48)}
            gap = reader.read_multi(data, start_sample=48, epoch=waiting.epoch)
            self.assertEqual((gap.sample_count, gap.planes), (48, ()))
            restored = reader.push(last)
            self.assertEqual(restored.status, "resynchronised")
            data = {LEFT: samples(1, 96, 48), RIGHT: samples(2, 96, 48)}
            frame = reader.read_multi(data, start_sample=96, epoch=restored.epoch)
            self.check_scene(frame, reader.metadata, 96, 48, restored.epoch)

    def test_bad_layout_and_retryable_pcm(self):
        for key, error in ((" ", ValueError), (RIGHT + "\0x", ValueError), (LEFT.lower(), ValueError), (3, TypeError)):
            with self.subTest(key=key), self.assertRaises(error):
                library.adm_serial_reader(sample_rate=48000, transports={LEFT: 1, key: 1})
        layout = {LEFT: 1, RIGHT: 2}
        with self.assertRaises(ValueError):
            library.adm_serial_reader(sample_rate=48000, transport_id=LEFT, transports=layout)
        with self.assertRaises(ooa.Error):
            library.adm_serial_reader(sample_rate=48000, channels=2, transports=layout)
        with library.adm_serial_reader(sample_rate=48000, transports=layout) as reader:
            reader.push(documents(second_track=2)[0][1])
            data = {LEFT: samples(1, 0, 1), RIGHT: array("f", [0.125, sample(2, 0)])}
            for wrong, error in (({LEFT: data[LEFT]}, ValueError), ({**data, RIGHT: array("f", [0])}, ValueError),
                                 ({**data, LEFT: array("d", [0])}, TypeError), ({**data, LEFT: array("f")}, ooa.Error)):
                with self.subTest(wrong=wrong), self.assertRaises(error):
                    reader.read_multi(wrong, start_sample=0, epoch=0)
            for start, epoch, error in ((0, 1, ooa.Error), (1, 0, ooa.Error), (1 << 63, 0, ValueError),
                                        (0, 1 << 64, ValueError)):
                with self.subTest(start=start, epoch=epoch), self.assertRaises(error):
                    reader.read_multi(data, start_sample=start, epoch=epoch)
            self.assertEqual(reader.remaining, 48)
            self.check_scene(reader.read_multi(data, start_sample=0, epoch=0), reader.metadata, 0, 1, 0, second=2)

    def test_native_render_after_readers_close(self):
        if not library.capabilities()["scene_render"]:
            self.skipTest("requires the scene renderer")
        main, extra, _ = waves()
        frames = []
        with library.adm_multi_reader({LEFT: main, RIGHT: extra}, epoch=EPOCH) as reader:
            frames.append(list(iter(lambda: reader.read_native(17), None)))
        with library.adm_serial_reader(sample_rate=48000, transports={LEFT: 1, RIGHT: 1}, epoch=EPOCH) as reader:
            frames.append([])
            for count, xml in documents():
                packet = reader.push(xml)
                start = packet.header.start_sample
                data = {RIGHT: samples(2, start, count), LEFT: samples(1, start, count)}
                frames[-1].append(reader.read_multi_native(data, start_sample=start, epoch=packet.epoch))
                for channel in data.values():
                    del channel[:]
            reader.reset()
        for sequence in frames:
            for frame in sequence:
                self.addCleanup(frame.release)
            for layout, width in (("5.1", 6), ("9.1.6", 16)):
                with self.subTest(layout=layout), library.renderer(layout, sample_rate=48000, epoch=EPOCH) as renderer:
                    start = 0
                    for frame in sequence:
                        output = renderer.process(frame)
                        self.assertEqual(len(output.planes), width)
                        for channel, plane in enumerate(output.planes, 1):
                            self.assertEqual(len(plane), len(output.planes[0]))
                            for i, actual in enumerate(plane, start):
                                self.assertAlmostEqual(actual, sample(channel, i) if channel <= 2 else 0, delta=1e-6)
                        start += len(output.planes[0])
                    self.assertEqual(start, 144)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--library", required=True)
    parser.add_argument("--python-dir", required=True)
    parser.add_argument("--gzip", action="store_true")
    args = parser.parse_args()
    from python_wrapper_tests import preload_sanitizer
    preload_sanitizer(args.library)
    sys.path.insert(0, args.python_dir)
    import ooa

    library = ooa.Library(args.library)
    unittest.main(argv=[sys.argv[0]])
