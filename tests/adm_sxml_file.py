# SPDX-License-Identifier: Apache-2.0
"""BS.2088-2 file delivery through the public Python ADM reader."""
import argparse
from array import array
import io
from pathlib import Path
import struct
import sys
import tempfile
import unittest
from unittest.mock import patch
from xml.etree import ElementTree

from fixtures import adm_multi, adm_sxml
from fixtures.adm_sxml import multi_transport, sample, wave


def azimuth(metadata):
    """Read the latest authored position from the current ADM snapshot."""
    root = ElementTree.fromstring(metadata.axml)
    channel = root.find(".//{*}audioChannelFormat[@audioChannelFormatID='AC_00031001']")
    return float(channel.findall(".//{*}position[@coordinate='azimuth']")[-1].text)


class AdmFileTests(unittest.TestCase):
    def test_file_capabilities(self):
        report = self.library.capability_report()
        self.assertTrue(self.library.can_read_adm_sxml() and report["adm_sxml"])
        self.assertTrue(self.library.can_read_adm_transports() and report["adm_transports"])
        self.assertEqual((self.library.can_read_adm_xml_gzip(), report["adm_xml_gzip"]), (self.gzip, self.gzip))

    def test_object_control_negotiation(self):
        supported = self.library.abi >= (1, 117)
        self.assertEqual(self.library.can_read_adm_object_controls(), supported)
        self.assertEqual(self.library.capability_report()["adm_object_controls"], supported)
        if supported:
            return
        with self.library.adm_reader(wave()) as reader:
            self.assertEqual(reader.metadata.bindings[0].object_controls, ())
            self.assertEqual(reader.read(1).planes[0][0], sample(2, 0))
        with self.assertRaises(ooa.CapabilityError) as error:
            self.library.adm_reader(b"", object_controls={"AO_1001": {"gain": .5}})
        self.assertEqual(error.exception.feature, "adm_object_controls")
        with self.library.adm_serial_reader(sample_rate=48000, channels=2) as reader:
            with self.assertRaises(ooa.CapabilityError):
                reader.set_object_controls({})

    def check_frame(self, frame, binding, start, epoch):
        self.assertEqual((frame.start_sample, frame.epoch, frame.sample_rate), (start, epoch, 48000))
        self.assertGreater(frame.sample_count, 0)
        end = start + frame.sample_count
        self.assertLessEqual(end, (start // 48 + 1) * 48)
        element, = frame.elements
        update, = frame.updates
        self.assertEqual((element.id, element.signal_ids, frame.signal_ids),
                         (binding.element_id, (binding.signal_id,), (binding.signal_id,)))
        track = binding.physical_track
        angle = (30, -30, 0)[start // 48] if binding.track_uid == "ATU_00000001" else 30
        self.assertEqual((update.kind, update.element_id, update.last.position),
                         ("adm_polar", element.id, (angle, 0, 1)))
        self.assertEqual(list(frame.plane(binding.signal_id)), [sample(track, i) for i in range(start, end)])

    def check_programme(self, source, bits, programme, *, carrier="sxml", documents=3, compressed=False, chna=True):
        with self.library.adm_reader(source, programme=programme, epoch=7) as reader:
            meta = reader.metadata
            self.assertEqual((meta.xml_carrier, meta.serial, meta.serial_documents, meta.xml_compressed),
                             (carrier, bool(documents), documents, compressed))
            self.assertEqual(meta.transport_id, "TP_0001" if documents else None)
            self.assertEqual((meta.sample_rate, meta.channels, meta.source_frames, meta.readable_frames),
                             (48000, 2, 144, 144))
            self.assertEqual((meta.sample_format, meta.bits_per_sample, meta.valid_bits_per_sample),
                             ("float" if bits == 32 else "integer", bits, bits))
            self.assertEqual({p.id: p.name for p in meta.programmes}, {"APR_1001": "Moving", "APR_1002": "Fixed"})
            self.assertEqual(meta.selected_programme, programme or "APR_1001")
            binding, = meta.bindings
            n = 2 if programme == "APR_1002" else 1
            self.assertEqual(binding.chna_row, 2 - n if chna else None)
            self.assertEqual((binding.track_uid, binding.physical_track, binding.channel_id, binding.pack_path),
                             (f"ATU_0000000{n}", 3 - n, f"AC_0003100{n}", (f"AP_0003100{n}",)))
            start = 0
            while (frame := reader.read(19)) is not None:
                self.check_frame(frame, binding, start, 7)
                self.assertLessEqual(frame.sample_count, 19)
                start += frame.sample_count
                self.assertEqual(reader.position, start)
            self.assertEqual(start, 144)
            self.assertIsNone(reader.read())

    def test_container_pcm_and_programme_selection(self):
        with tempfile.TemporaryDirectory() as directory:
            for container, bits in (("RIFF", 16), ("BW64", 24), ("RF64", 32)):
                with self.subTest(container=container, bits=bits):
                    data = wave(container, bits)
                    path = Path(directory) / f"{container}.wav"
                    path.write_bytes(data)
                    self.check_programme(path, bits, None)
                    stream = io.BytesIO(data)
                    self.check_programme(stream, bits, "APR_1002")
                    self.assertFalse(stream.closed)

    def test_divided_frames_and_optional_tables(self):
        self.check_programme(wave(divided=True), 24, "APR_1001", documents=4)
        self.check_programme(wave(chna=False, alignment=False), 24, "APR_1002", chna=False)

    def test_flow_uuid_spelling(self):
        # Change just the opening document, across a frame or a chunk boundary.
        flow = b"6dc88b02-299d-4970-a6d6-320846c735d2"
        for divided in (False, True):
            with self.subTest(divided=divided):
                data = wave(divided=divided)
                self.check_programme(data.replace(flow, flow.upper(), 1), 24, "APR_1001",
                                     documents=4 if divided else 3)
                self.rejected(data.replace(flow, b"7" + flow[1:], 1), stage="timeline")

    def test_missing_scheduled_static_chunk(self):
        from fixtures.adm_sxml import _document

        first = _document(24, 0, 1).replace(b'type="divided"', b'type="divided" countToSameChunk="2"')
        docs = [(0, first)] + [(48, _document(24, k, 2)) for k in range(3)]
        self.rejected(wave(divided=True, documents=docs), stage="timeline")
        docs.insert(3, (0, _document(24, 2, 1)))
        self.check_programme(wave(divided=True, documents=docs), 24, "APR_1001", documents=5)

    def test_transport_directory_uses_opening_header(self):
        # The damaged second frame only matters when opening a presentation.
        data = multi_transport(static="axml").replace(b"FF_00000002", b"FF_0000000Z")
        pcm = data.index(b"data") + 8

        class HeadersOnly(io.BytesIO):
            def read(self, size=-1):
                if self.tell() < pcm + 144 * 6 and self.tell() + size > pcm:
                    raise OSError("transport discovery read PCM")
                return super().read(size)

        stream = HeadersOnly(data)
        stream.seek(17)
        mappings = self.library.adm_transports(stream)
        self.assertFalse(stream.closed)
        stream.close()
        self.assertEqual(mappings, (ooa.adm.AdmTransport("TP_0002", "Alternate", 2, 2),
                                    ooa.adm.AdmTransport("TP_0001", "Main", 2, 2)))
        self.rejected(data, stage="xml", transport_id=mappings[0].id)

        def one_uid(xml):
            unused = b"<audioTrackUIDRef>ATU_00000002</audioTrackUIDRef></audioTrack>"
            return xml.replace(b'numIDs="2"', b'numIDs="1"').replace(unused, b"</audioTrack>")

        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "single.wav"
            path.write_bytes(wave(edit_xml=one_uid))
            single, = self.library.adm_transports(path)
        self.assertEqual(single, ooa.adm.AdmTransport("TP_0001", None, 2, 1))
        with self.assertRaises(ooa.Error) as error:
            self.library.adm_transports(wave(carrier="axml"))
        self.assertEqual((error.exception.status_name, error.exception.diagnostic["stage"]),
                         ("unsupported", "container"))

    def test_source_snapshot_survives_caller_mutation(self):
        for sliced in (False, True):
            data = bytearray(multi_transport())
            if sliced:
                data = bytearray(b"prefix") + data + b"suffix"
            source = memoryview(data)[6:-6] if sliced else data
            with self.library.adm_reader(source, transport_id="TP_0002") as reader:
                data[:] = bytes(len(data))
                reader.seek(97)
                self.assertEqual(reader.read(2).planes[0].tolist(), [sample(1, 97), sample(1, 98)])

    def test_transport_selection_and_seek(self):
        for divided in (False, True):
            data = multi_transport(divided=divided, static="axml", compressed=divided and self.gzip)
            alternate, main = self.library.adm_transports(data)
            for transport, programme, track, carrier in (
                    (main, "APR_1001", 2, "sxml"), (alternate, "APR_1001", 1, None), (alternate, "APR_1002", 2, None)):
                with self.subTest(divided=divided, transport=transport.id, programme=programme):
                    with self.library.adm_reader(data, transport_id=transport.id, programme=programme,
                                                 xml_carrier=carrier) as reader:
                        meta = reader.metadata
                        binding, = meta.bindings
                        self.assertEqual((meta.xml_carrier, meta.transport_id, meta.selected_programme),
                                         ("sxml", transport.id, programme))
                        self.assertEqual((binding.track_uid, binding.physical_track, binding.chna_row),
                                         ("ATU_0000000" + programme[-1], track, None))
                        for start in (0, 48, 96):
                            self.check_frame(reader.read(), binding, start, 0)
                            self.assertEqual(reader.current_metadata.transport_id, transport.id)
                        last = reader.current_metadata
                        for epoch, start in enumerate((51, 3, 112), 1):
                            reader.seek(start)
                            current = reader.current_metadata
                            self.assertEqual((current.transport_id, current.bindings, current.serial_document),
                                             (transport.id, (binding,), meta.serial_document + start // 48))
                            self.check_frame(reader.read(4), binding, start, epoch)
                    self.assertEqual((meta.transport_id, azimuth(meta), last.transport_id, azimuth(last)),
                                     (transport.id, 30, transport.id, 0))

    def test_transport_selection_and_binding_failures(self):
        data = multi_transport()
        self.rejected(data, "unsupported", "xml")
        self.rejected(data, "not_found", "binding", transport_id="TP_9999")
        self.rejected(multi_transport(chna=True), stage="binding", transport_id="TP_0002")
        changed = data.rsplit(b"TP_0002", 1)
        self.rejected(b"TP_0003".join(changed), "not_found", "binding", transport_id="TP_0002")

        def omit_transport(xml):
            start = xml.find(b"<transportTrackFormat ")
            return xml if start < 0 else xml[:start] + xml[xml.index(b"</frameHeader>"):]

        chna = wave(edit_xml=omit_transport)
        self.assertEqual(self.library.adm_transports(chna), ())
        with self.library.adm_reader(chna) as reader:
            self.assertIsNone(reader.metadata.transport_id)
            self.assertEqual(reader.metadata.bindings[0].physical_track, 2)
        self.rejected(chna, "not_found", "binding", transport_id="TP_0001")

    def test_divided_frame_uses_last_declared_interfaces(self):
        from fixtures.adm_sxml import _document

        first, last = (_document(24, 0, i) for i in (1, 2))
        start = first.index(b"<transportTrackFormat ")
        mapping = first[start:first.index(b"</frameHeader>")].replace(b"TP_0001", b"TP_0002")
        last = last.replace(b"</frameHeader>", mapping + b"</frameHeader>")
        data = wave(chna=False, divided=True, compressed=self.gzip,
                    documents=[(0, first), (48, last)] + [
                        (48, _document(24, i, 2)) for i in (1, 2)])
        mapping, = self.library.adm_transports(data)
        self.assertEqual(mapping.id, "TP_0002")
        for choice in (None, mapping.id):
            with self.library.adm_reader(data, transport_id=choice) as reader:
                for pos in (0, 49, 106, 2):
                    reader.seek(pos)
                    self.assertEqual(reader.current_metadata.transport_id, mapping.id)
                    self.assertEqual(reader.read(1).planes[0][0], sample(2, pos))
        self.rejected(data, "not_found", "binding", transport_id="TP_0001")

    def test_divided_transport_diagnostics_point_into_the_static_chunk(self):
        def invalid_track(xml):
            return xml.replace(b'trackID="1"', b'trackID="9"', 1)

        for compressed in (False, True) if self.gzip else (False,):
            data = multi_transport(divided=True, compressed=compressed, edit_xml=invalid_track)
            error = self.rejected(data, stage="xml", transport_id="TP_0002")
            offset = data.index(b"sxml") + 30 if compressed else data.index(b'<audioTrack trackID="9"')
            self.assertEqual(error["byte"], offset)

    def test_inherited_mapping_expires_on_complete_chunk_set(self):
        from fixtures.adm_sxml import _document

        full = (48, _document(24, 0))
        middle = (48, _document(24, 1, 2))
        final = (48, _document(24, 2, 2))
        part = _document(24, 2, 1)
        part = part[:part.index(b"<transportTrackFormat ")] + part[part.index(b"</frameHeader>"):]
        with self.library.adm_reader(wave(chna=False, documents=[full, middle, final]),
                                     transport_id="TP_0001") as reader:
            reader.seek(97)
            self.assertEqual(reader.current_metadata.transport_id, "TP_0001")
            self.assertEqual(reader.read(1).planes[0][0], sample(2, 97))
        complete = [full, middle, (0, part), final]
        self.rejected(wave(chna=False, documents=complete), "not_found", "binding", transport_id="TP_0001")
        with self.library.adm_reader(wave(documents=complete)) as reader:
            reader.seek(97)
            self.assertIsNone(reader.current_metadata.transport_id)
            self.assertEqual(reader.read(1).planes[0][0], sample(2, 97))

    def test_programmes_can_use_disjoint_transport_tracks(self):
        def split(xml):
            start = xml.find(b"<transportTrackFormat ")
            if start < 0:
                return xml
            # Each programme needs its own interface. Both use track 1
            # within that interface, so physical track numbers alone cannot bind them.
            mappings = "".join(
                f'<transportTrackFormat transportID="TP_000{n}"><audioTrack trackID="1">'
                f'<audioTrackUIDRef>ATU_0000000{n}</audioTrackUIDRef></audioTrack></transportTrackFormat>'
                for n in (1, 2))
            return xml[:start] + mappings.encode() + xml[xml.index(b"</frameHeader>"):]

        data = wave(chna=False, edit_xml=split)
        self.assertEqual([(t.track_count, t.uid_count) for t in self.library.adm_transports(data)], [(1, 1), (1, 1)])
        for n in (1, 2):
            transport = f"TP_000{n}"
            with self.library.adm_reader(data, transport_id=transport, programme=f"APR_100{n}") as reader:
                self.assertEqual(reader.metadata.bindings[0].track_uid, f"ATU_0000000{n}")
                self.assertEqual(sum(frame.sample_count for frame in reader), 144)
            self.rejected(data, "binding_unresolved", "binding", transport_id=transport, programme=f"APR_100{3 - n}")

    def test_transport_selection_requires_valid_id_and_negotiated_entry(self):
        stream = io.BytesIO(wave())
        for identifier, carrier in (("", None), (" \t", None), ("TP_0001\0x", None),
                                    ("TP_0001", "axml"), ("TP_0001", "bxml")):
            with self.subTest(identifier=identifier, carrier=carrier), self.assertRaises(ValueError):
                self.library.adm_reader(stream, transport_id=identifier, xml_carrier=carrier)
        with self.assertRaises(TypeError):
            self.library.adm_reader(stream, transport_id=1)
        for old in (True, False):
            with self.subTest(old=old), patch.dict(self.library._calls), \
                    patch.object(self.library, "abi", (1, 51) if old else self.library.abi):
                if not old:
                    self.library._calls.pop("adm_file_transports")
                self.assertFalse(self.library.can_read_adm_transports())
                self.assertFalse(self.library.capability_report()["adm_transports"])
                with self.assertRaises(ooa.CapabilityError):
                    self.library.adm_transports(stream)
                with self.assertRaises(ooa.CapabilityError):
                    self.library.adm_reader(stream, transport_id="TP_0001")
                self.assertEqual(stream.tell(), 0)
                with self.library.adm_reader(wave()) as reader:
                    self.assertEqual(reader.read(1).planes[0][0], sample(2, 0))

    def test_transport_callback_failures(self):
        stream = io.BytesIO(multi_transport())
        with patch.object(stream, "read", side_effect=OSError), self.assertRaises(ooa.Error) as error:
            self.library.adm_transports(stream)
        self.assertIsInstance(error.exception.__cause__, OSError)
        self.assertEqual((error.exception.status_name, error.exception.diagnostic["byte"]), ("io_error", 0))
        with patch("ooa.adm.AdmTransport", side_effect=MemoryError) as copy, self.assertRaises(MemoryError):
            self.library.adm_transports(stream)
        self.assertEqual(copy.call_count, 1)
        self.assertEqual(len(self.library.adm_transports(stream)), 2)

    def test_source_precision(self):
        # The low bit of signed PCM24 and an out-of-range float must survive conversion.
        for bits, encoded, expected in ((24, b"\x01\x00\x00", 2**-23), (32, struct.pack("<f", -1.125), -1.125)):
            data = bytearray(wave(bits=bits))
            track2 = data.index(b"data") + 8 + bits // 8
            data[track2:track2 + len(encoded)] = encoded
            with self.subTest(bits=bits), self.library.adm_reader(data) as reader:
                self.assertEqual(reader.read(1).planes[0][0], expected)

    def test_static_axml_and_bxml(self):
        for carrier in ("axml", "bxml"):
            with self.subTest(carrier=carrier):
                self.check_programme(wave(carrier=carrier), 24, "APR_1001", carrier=carrier, documents=0)
        with self.library.adm_reader(wave(carrier="axml")) as plain, \
                self.library.adm_reader(wave(carrier="bxml")) as binary:
            self.assertEqual(binary.metadata.axml, plain.metadata.axml)
            self.assertEqual(list(binary), list(plain))

    def test_static_and_serial_presentations_share_pcm(self):
        for static in ("axml", "bxml"):
            data = wave(static=static)
            for choice, name, angle in ((None, "Archive", 30), (static, "Archive", 30), ("sxml", "Moving", -30)):
                with self.subTest(static=static, choice=choice), self.library.adm_reader(
                        data, xml_carrier=choice) as reader:
                    meta = reader.metadata
                    self.assertEqual(meta.xml_carrier, choice or static)
                    self.assertEqual(next(p.name for p in meta.programmes if p.id == meta.selected_programme), name)
                    reader.seek(48)
                    frame = reader.read(2)
                    self.assertEqual(frame.updates[0].last.position, (angle, 0, 1))
                    self.assertEqual(list(frame.plane(meta.bindings[0].signal_id)), [sample(2, 48), sample(2, 49)])
                    self.assertEqual(reader.current_metadata.serial_document, 2 if choice == "sxml" else 0)

    def test_xml_carrier_selection_requires_the_requested_chunk(self):
        for present, missing in (("sxml", "axml"), ("axml", "bxml"), ("bxml", "sxml")):
            with self.subTest(present=present, missing=missing):
                self.rejected(wave(carrier=present), "unsupported", xml_carrier=missing)
        data = wave(carrier="axml")
        with self.assertRaises(ValueError):
            self.library.adm_reader(data, xml_carrier="serial")
        with self.assertRaises(TypeError):
            self.library.adm_reader(data, xml_carrier=2)
        with patch.object(self.library, "abi", (1, 50)):
            with self.assertRaises(ooa.CapabilityError):
                self.library.adm_reader(data, xml_carrier="axml")
            with self.library.adm_reader(data) as reader:
                self.assertEqual(reader.read(1).sample_count, 1)

    def test_seek_replays_state_and_retains_snapshots(self):
        for divided in (False, True):
            # The last full frame needs the preceding rightward target to start its ramp.
            data = wave(divided=divided).replace(b"<jumpPosition>1", b"<jumpPosition>0")
            with self.subTest(divided=divided), self.library.adm_reader(data) as reader:
                binding, = reader.metadata.bindings
                first = 2 if divided else 1
                self.assertEqual((reader.metadata.serial_document, azimuth(reader.metadata)), (first, 30))
                for epoch, start in enumerate((101, 48, 47, 96, 0, 79, 143), 11):
                    reader.seek(start, epoch=epoch)
                    self.assertEqual((reader.position, reader.epoch), (start, epoch))
                    current = reader.current_metadata
                    self.assertEqual((current.serial_document, azimuth(current)),
                                     (first + start // 48, (30, -30, 0)[start // 48]))
                    frame = reader.read()
                    self.check_frame(frame, binding, start, epoch)
                    if start >= 96:
                        ramp, = frame.updates
                        self.assertEqual((ramp.begin_sample, ramp.end_sample, ramp.first.position),
                                         (96, 144, (-30, 0, 1)))
                    self.assertEqual(reader.current_metadata, current)
                self.assertIsNone(reader.read())
                reader.seek(144)
                self.assertIsNone(reader.read())
                reader.seek(48, epoch=27)
                middle = reader.current_metadata
                with self.assertRaises(ooa.Error) as error:
                    reader.seek(145)
                self.assertEqual((error.exception.status_name, reader.position, reader.epoch),
                                 ("invalid_argument", 48, 27))
                self.check_frame(reader.read(), binding, 48, 27)
                self.check_frame(reader.read(), binding, 96, 27)
                self.assertEqual(azimuth(reader.current_metadata), 0)
            self.assertEqual((azimuth(reader.metadata), azimuth(middle)), (30, -30))

    def test_full_frame_seek_reads_only_the_required_predecessor(self):
        from fixtures.adm_sxml import _document

        class Source(io.BytesIO):
            documents = 0

            def read(self, size=-1):
                data = super().read(size)
                if data.startswith(b"<frame "):
                    self.documents += 1
                return data

        def full(xml):
            if b"FF_00000002" in xml:
                xml = _document(24, 1, full=True)
            return xml.replace(b"<jumpPosition>1", b"<jumpPosition>0")

        source = Source(wave(edit_xml=full))
        with self.library.adm_reader(source) as reader:
            frames = list(reader)
            last = reader.current_metadata
            source.documents = 0
            reader.seek(96)
            self.assertEqual(reader.read().updates, frames[-1].updates)
            self.assertEqual(reader.current_metadata, last)
            self.assertEqual(source.documents, 2)

    def test_committed_snapshot_after_io_failures_at_metadata_boundary(self):
        class Stream(io.BytesIO):
            fail_at = None

            def read(self, size=-1):
                if self.tell() == self.fail_at:
                    self.fail_at = None
                    raise OSError("interrupted input")
                return super().read(size)

        data = wave()
        source = Stream(data)
        with self.library.adm_reader(source, epoch=2) as reader:
            binding, = reader.metadata.bindings
            self.check_frame(reader.read(), binding, 0, 2)
            # Interrupt the next document, then the PCM read following its replay.
            xml = data.index(b"<frame ", data.index(b"<frame ") + 1)
            pcm = data.index(b"data") + 8 + 48 * 6
            for offset in (xml, pcm):
                source.fail_at = offset
                with self.assertRaises(ooa.Error) as error:
                    reader.read()
                self.assertEqual((error.exception.status_name, error.exception.diagnostic["byte"]),
                                 ("io_error", offset))
                self.assertIsInstance(error.exception.__cause__, OSError)
                self.assertEqual((reader.position, reader.epoch), (48, 2))
                self.assertEqual(reader.current_metadata, reader.metadata)
            reader.seek(48)
            self.check_frame(reader.read(), binding, 48, 3)
            self.assertEqual(azimuth(reader.current_metadata), -30)

    def test_seek_to_programme_end_retains_last_readable_snapshot(self):
        for n in (1, 2):
            def trim(xml):
                return xml.replace(b'audioProgrammeName="Moving"',
                                   f'audioProgrammeName="Moving" end="00:00:00.00{n}00"'.encode())

            with self.subTest(n=n), self.library.adm_reader(wave(edit_xml=trim)) as reader:
                self.assertEqual(sum(frame.sample_count for frame in reader), n * 48)
                last = reader.current_metadata
                self.assertEqual(last.serial_document, n)
                reader.seek(n * 48)
                self.assertIsNone(reader.read())
                self.assertEqual(reader.current_metadata, last)

    def test_scene_boundary_limits_pcm_read(self):
        def split(xml):
            if b"FF_00000001" not in xml:
                return xml.replace(b"AB_00031001_0000000", b"AB_00031001_0000001")
            start = xml.index(b"<audioBlockFormat ")
            end = xml.index(b"</audioBlockFormat>") + len(b"</audioBlockFormat>")
            block = xml[start:end].replace(b'lduration="48', b'lduration="24')
            second = block.replace(b'_00000001"', b'_00000002"').replace(b'lstart="0', b'lstart="24')
            return xml[:start] + block + second + xml[end:]

        source = bytearray(wave(bits=32, edit_xml=split))
        struct.pack_into("<f", source, source.index(b"data") + 8 + 24 * 8, float("nan"))
        with self.library.adm_reader(source) as reader:
            self.assertEqual(reader.read(48).sample_count, 24)
            with self.assertRaises(ooa.Error) as error:
                reader.read(48)
            self.assertEqual((error.exception.status_name, reader.position), ("corrupt", 24))

    def test_seek_restores_object_offset_and_source_pcm(self):
        def shift_first_snapshot(xml):
            if b'FF_00000001' in xml:
                return xml.replace(b"</audioObject>", b'<positionOffset coordinate="azimuth">-60</positionOffset>'
                                   b"</audioObject>", 1)
            return xml

        # Fixed programme on track 1, authored at +30 degrees. Frame 2
        # inherits the shift and frame 3 withdraws it in a full snapshot.
        data = wave(edit_xml=shift_first_snapshot)
        render = self.library.capabilities()["scene_render"]
        with self.library.adm_reader(data, programme="APR_1002") as reader:
            for start in (100, 53, 7, 96, 95):
                reader.seek(start)
                frame = reader.read(13)
                angle = -30 if start < 96 else 30
                self.assertEqual(frame.updates[0].last.position, (angle, 0, 1))
                count = min(13, 48 - start % 48)
                samples = [sample(1, i) for i in range(start, start + count)]
                self.assertEqual(list(frame.planes[0]), samples)
                if not render:
                    continue
                active_channel = 1 if angle < 0 else 0
                for layout in ("2.0", "5.1", "7.1", "7.1.2"):
                    with self.library.renderer(layout, sample_rate=48000, epoch=frame.epoch) as renderer:
                        output = renderer.process(frame)
                    for ch, plane in enumerate(output.planes):
                        self.assertEqual(len(plane), count)
                        for actual, source in zip(plane, samples):
                            self.assertAlmostEqual(actual, source if ch == active_channel else 0, delta=1e-6)

    def test_render_native_frames_after_reader_close(self):
        if not self.library.capabilities()["scene_render"]:
            self.skipTest("requires the scene renderer")
        with self.library.adm_reader(wave(divided=True, compressed=self.gzip), epoch=3) as reader:
            frames = list(iter(lambda: reader.read_native(13), None))
        for frame in frames:
            self.addCleanup(frame.release)
        front = ["front_left", "front_right", "centre"]
        for layout, width in (("2.0", 2), ("5.1", 6), ("7.1", 8), ("5.1.4", 10),
                              ("7.1.2", 10), ("7.1.4", 12), ("9.1.6", 16)):
            with self.subTest(layout=layout), self.library.renderer(layout, sample_rate=48000, epoch=3) as renderer:
                self.assertEqual([s.name for s in renderer.speakers[:3]], front[:width])
                start = 0
                for frame in frames:
                    output = renderer.process(frame)
                    self.assertEqual(len(output.planes), width)
                    for channel, plane in enumerate(output.planes):
                        self.assertEqual(len(plane), len(output.planes[0]))
                        for i, actual in enumerate(plane, start):
                            # Centre is a phantom image at equal power in stereo.
                            gain = 2**-0.5 if width == 2 and i >= 96 else float(channel == i // 48)
                            self.assertAlmostEqual(actual, sample(2, i) * gain, delta=1e-6)
                    start += len(output.planes[0])
                self.assertEqual(start, 144)

    def rejected(self, data, status="corrupt", stage="container", **options):
        with self.assertRaises(ooa.Error) as error:
            with self.library.adm_reader(data, **options):
                self.fail("unexpectedly opened invalid input")
        self.assertEqual((error.exception.status_name, error.exception.diagnostic["stage"]),
                         (status, stage), str(error.exception))
        return error.exception.diagnostic

    def test_sample_counts_and_alignment_points(self):
        raw = wave()
        start = raw.index(b"sxml") + 8
        table_size, = struct.unpack_from("<Q", raw, start + 2)
        first = start + 14
        length, = struct.unpack_from("<I", raw, first)
        points = start + 10 + table_size
        for name, offset, fmt, value in (
            ("table size excludes count", start + 2, "<Q", table_size - 4),
            ("subchunk size includes header", first, "<I", length + 8),
            ("sample count differs from PCM", first + 4, "<I", 47),
            ("alignment point inside XML", points + 4, "<Q", 22),
            ("alignment point on wrong sample", points + 28, "<Q", 95),
            ("missing final alignment point", points, "<I", 3),
        ):
            with self.subTest(fault=name):
                data = bytearray(raw)
                struct.pack_into(fmt, data, offset, value)
                self.rejected(data)
        # The sum still matches the file, but each interval must match its XML frame.
        data = bytearray(raw)
        struct.pack_into("<I", data, first + 4, 47)
        struct.pack_into("<I", data, first + 8 + length + 4, 49)
        self.rejected(data, stage="timeline")

    def test_metadata_clock_and_track_conflicts(self):
        data = wave()
        self.rejected(data, "not_found", "binding", programme="APR_10AA")
        malformed = data.replace(b"FF_00000002", b"FF_0000000Z")
        error = self.rejected(malformed, stage="xml")
        self.assertEqual(error["byte"], malformed.index(b"<frameFormat ", malformed.index(b"</frame>")))
        self.rejected(data.replace(b'start="00:00:00.00000"', b'start="00:00:00.00050"', 1), stage="timeline")
        self.rejected(data.replace(b'start="00:00:00.00100"', b'start="00:00:00.00150"'), stage="timeline")
        # Swap both CHNA rows' physical indices, keeping each reference valid.
        rows = bytearray(data)
        offset = rows.index(b"chna") + 12
        rows[offset], rows[offset + 40] = rows[offset + 40], rows[offset]
        self.assertEqual(self.rejected(rows, stage="binding")["chna_row"], 0)
        # A new full snapshot cannot silently move the same signal to another track.
        remapped = bytearray(wave(chna=False))
        a, b = (remapped.rindex(f'trackID="{track}"'.encode()) + len(b'trackID="') for track in (1, 2))
        remapped[a], remapped[b] = remapped[b], remapped[a]
        self.rejected(remapped, "unsupported", "binding")

    def test_xml_compression(self):
        for carrier in ("sxml", "bxml"):
            with self.subTest(carrier=carrier):
                data = bytearray(wave(carrier=carrier, compressed=True))
                start = data.index(carrier.encode()) + 8
                if self.gzip:
                    self.check_programme(data, 24, None, carrier=carrier, documents=3 if carrier == "sxml" else 0,
                                         compressed=True)
                    # Damage the gzip trailer while preserving all chunk boundaries.
                    if carrier == "sxml":
                        size, = struct.unpack_from("<I", data, start + 14)
                        end = start + 22 + size
                    else:
                        size, = struct.unpack_from("<I", data, start - 4)
                        end = start + size
                    damaged = data.copy()
                    damaged[end - 8] ^= 1
                    self.rejected(damaged)
                else:
                    self.rejected(data, "unsupported")
                struct.pack_into("<H", data, start, 2)
                self.rejected(data, "unsupported")


def object_range(lo, hi, left, right):
    return f"""<audioObjectInteraction onOffInteract="1" gainInteract="1" positionInteract="1">
      <gainInteractionRange bound="min">{lo}</gainInteractionRange>
      <gainInteractionRange bound="max">{hi}</gainInteractionRange>
      <positionInteractionRange coordinate="azimuth" bound="min">{left}</positionInteractionRange>
      <positionInteractionRange coordinate="azimuth" bound="max">{right}</positionInteractionRange>
    </audioObjectInteraction>"""


def shared_object():
    # One physical signal, the same object under two contents. The parent
    # and the block each supply half gain and opposite azimuth offsets.
    xml = f"""<audioFormatExtended version="ITU-R_BS.2076-3">
    <audioProgramme audioProgrammeID="APR_1001" audioProgrammeName="Both">
      <audioContentIDRef>ACO_1001</audioContentIDRef><audioContentIDRef>ACO_1002</audioContentIDRef>
    </audioProgramme>
    <audioContent audioContentID="ACO_1001" audioContentName="Left">
      <audioObjectIDRef>AO_1003</audioObjectIDRef><alternativeValueSetIDRef>AVS_1001_0001</alternativeValueSetIDRef>
    </audioContent>
    <audioContent audioContentID="ACO_1002" audioContentName="Right">
      <audioObjectIDRef>AO_1003</audioObjectIDRef>
    </audioContent>
    <audioObject audioObjectID="AO_1003" audioObjectName="Parent" interact="1">
      <gain>0.5</gain><positionOffset coordinate="azimuth">-10</positionOffset>
      <audioObjectIDRef>AO_1001</audioObjectIDRef>
    </audioObject>
    <audioObject audioObjectID="AO_1001" audioObjectName="Point" interact="1">
      <audioPackFormatIDRef>AP_00031001</audioPackFormatIDRef><audioTrackUIDRef>ATU_00000001</audioTrackUIDRef>
      <gain>0.75</gain><positionOffset coordinate="azimuth">-30</positionOffset>
      {object_range(.5, .75, -60, -30)}
      <alternativeValueSet alternativeValueSetID="AVS_1001_0001">
        <positionOffset coordinate="azimuth">30</positionOffset><gain>0.125</gain>
        {object_range(.125, .25, 30, 60)}
      </alternativeValueSet>
    </audioObject>
    <audioPackFormat audioPackFormatID="AP_00031001" audioPackFormatName="Point">
      <audioChannelFormatIDRef>AC_00031001</audioChannelFormatIDRef>
    </audioPackFormat>
    <audioChannelFormat audioChannelFormatID="AC_00031001" audioChannelFormatName="Point">
      <audioBlockFormat>
        <position coordinate="azimuth">10</position><position coordinate="elevation">0</position><gain>0.5</gain>
      </audioBlockFormat>
    </audioChannelFormat>
    </audioFormatExtended>"""
    return adm_multi._wave((1,), 24, adm_sxml._chunk(b"axml", xml.encode()))


def interactive(xml):
    return xml.replace(b'audioObjectName="Fixed">', b'audioObjectName="Fixed" interact="1">')


class ObjectControlTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if not cls.library.can_read_adm_object_controls():
            raise unittest.SkipTest("requires ADM object controls")
        cls.render = cls.library.capabilities()["scene_render"]

    def check_speakers(self, frame, gains):
        samples = [sample(1, i) for i in range(frame.start_sample, frame.start_sample + frame.sample_count)]
        self.assertEqual(list(frame.planes[0]), samples)
        if self.render:
            with self.library.renderer("2.0", sample_rate=48000, epoch=frame.epoch) as renderer:
                output = renderer.process(frame)
            self.assertEqual((len(output.planes), output.sample_count), (2, len(samples)))
            for gain, plane in zip(gains, output.planes):
                for value, x in zip(plane, samples):
                    self.assertAlmostEqual(value, x * gain, delta=1e-6)

    def test_shared_paths_and_ranges(self):
        source = shared_object()
        with self.library.adm_reader(source) as reader:
            self.check_speakers(reader.read(), (.5 * .125 * .5, .5 * .75 * .5))
        controls = {"AO_1003": {"gain": .25}, "AO_1001": {"gain": .375, "mute": False, "azimuth": 0}}
        with self.library.adm_reader(source, object_controls=controls) as reader:
            bindings = reader.metadata.bindings
            frame = reader.read()
        self.assertEqual([b.alternative_value_sets for b in bindings], [(None, "AVS_1001_0001"), (None, None)])
        for b, gain, angle in zip(bindings, ((.25, .125, .25), (.5, .5, .75)), ((30, 30, 60), (-30, -60, -30))):
            self.assertEqual(b.object_path, (("AO_1003", 0), ("AO_1001", 0)))
            parent, leaf = b.object_controls
            self.assertIn(ooa.adm.AdmControlRange("gain", .25, 0, float("inf")), parent)
            self.assertEqual(leaf, (ooa.adm.AdmControlRange("gain", *gain),
                                    ooa.adm.AdmControlRange("mute", False, 0, 1),
                                    ooa.adm.AdmControlRange("azimuth", *angle)))
        self.assertEqual([(u.last.position, u.last.gain) for u in frame.updates],
                         [((30, 0, 1), .25 * .25 * .5), ((-30, 0, 1), .25 * .5 * .5)])
        self.check_speakers(frame, (.25 * .25 * .5, .25 * .5 * .5))
        with self.library.adm_reader(source, object_controls={"AO_1001": {"mute": True}}) as reader:
            self.check_speakers(reader.read(), (0., 0.))

    def test_input_and_presentation_errors(self):
        source = shared_object()
        for values, error in (({}, ValueError), ([], TypeError), ({"mute": 1}, TypeError), ({"gain": True}, TypeError),
                              ({"gain": -1}, ValueError), ({"gain": float("nan")}, ValueError),
                              ({"x": float("inf")}, ValueError), ({"z": 10**400}, ValueError),
                              ({"pan": 0}, ValueError), ({"elevation": "0"}, TypeError)):
            with self.subTest(values=values), self.assertRaises(error):
                self.library.adm_reader(source, object_controls={"AO_1001": values})
        for name, values in (("AO_1002", {"gain": 1}), ("AO_1001", {"distance": .5}), ("AO_1003", {"mute": True})):
            with self.subTest(name=name), self.assertRaises(ooa.Error) as error:
                self.library.adm_reader(source, object_controls={name: values})
            self.assertEqual((error.exception.status_name, error.exception.diagnostic["stage"]),
                             ("invalid_argument", "binding"))
        with self.assertRaises(ooa.Error) as error:
            self.library.adm_reader(source, object_controls={"AO_1003": {"x": .25}})
        self.assertEqual((error.exception.status_name, error.exception.diagnostic["stage"]), ("unsupported", "timeline"))

    def test_sxml_permissions_and_seek(self):
        def edits(xml):
            if b"FF_00000001" in xml:
                return interactive(xml).replace(b"</audioObject>", object_range(.25, .5, -60, 0).encode()
                                                + b"</audioObject>", 1)
            return xml

        controls = {"AO_1002": {"gain": .75, "azimuth": -70}}
        with self.library.adm_reader(wave(edit_xml=edits), programme="APR_1002", object_controls=controls) as reader:
            controls["AO_1002"].clear()
            # The intermediate frame inherits the interaction. The next full one drops it.
            for start in (100, 53, 7, 96, 95):
                reader.seek(start)
                frame = reader.read(13)
                self.assertEqual(bool(reader.current_metadata.bindings[0].object_controls[0]), start < 96)
                self.assertEqual(frame.updates[0].last.position, (-30 if start < 96 else 30, 0, 1))
                self.check_speakers(frame, (0., .5) if start < 96 else (1., 0.))

    def test_coordinate_axes(self):
        def cartesian(xml):
            root = ElementTree.fromstring(interactive(xml))
            block = root.find(".//audioChannelFormat[@audioChannelFormatID='AC_00031002']/audioBlockFormat")
            block.insert(0, ElementTree.fromstring("<cartesian>1</cartesian>"))
            for p, axis, value in zip(block.findall("position"), "XY", ("-0.5", "0.5")):
                p.set("coordinate", axis)
                p.text = value
            ElementTree.SubElement(block, "position", coordinate="Z").text = "0"
            return ElementTree.tostring(root, encoding="utf-8")

        for edit, values, position in ((cartesian, {"x": .25, "y": -.125, "z": .5}, (-.25, .375, .5)),
                                       (interactive, {"azimuth": 160, "elevation": 15, "distance": -.5}, (-170, 15, .5))):
            with self.library.adm_reader(wave(edit_xml=edit), programme="APR_1002",
                                         object_controls={"AO_1002": values}) as reader:
                self.assertEqual(reader.read().updates[0].last.position, position)

    def test_multi_transport(self):
        first, second, _ = adm_multi.waves(edit_xml=interactive)
        controls = {"AO_1002": {"gain": .25, "azimuth": 60}}
        with self.library.adm_multi_reader({"TP_0001": first, "TP_0002": second}, object_controls=controls) as reader:
            frame = reader.read()
            self.assertEqual([(u.last.position, u.last.gain) for u in frame.updates],
                             [((30, 0, 1), 1.), ((30, 0, 1), .25)])

    def test_serial_update_and_buffered_snapshots(self):
        pcm = array("f", (sample(ch, i) for i in range(144) for ch in (1, 2)))
        for buffered in (False, True):
            with self.subTest(buffered=buffered), self.library.adm_serial_reader(
                    sample_rate=48000, channels=2, programme="APR_1002", matrix_fir=buffered,
                    object_controls={"AO_1002": {"gain": .25}}) as reader:
                frames = []
                for i in range(3):
                    reader.push(interactive(adm_sxml._document(32, i)))
                    if i == 0:
                        reader.set_object_controls({"AO_1002": {"gain": .75, "azimuth": -60}})
                        with self.assertRaises(ooa.Error) as error:
                            reader.set_object_controls({"bad-id": {"gain": .5}})
                        self.assertEqual(error.exception.status_name, "invalid_argument")
                    elif i == 1:
                        reader.set_object_controls({})
                    block = pcm[96 * i:96 * (i + 1)]
                    if buffered:
                        self.assertEqual(reader.write(block), 48)
                    else:
                        frames.append((reader.read(block), reader.metadata))
                if buffered:
                    reader.finish()
                    frames.extend(iter(reader.pull, None))
            self.assertEqual(len(frames), 3)
            for (frame, meta), expected in zip(frames, ((.25, 0.), (0., .75), (1., 0.))):
                self.check_speakers(frame, expected)
                gain = meta.bindings[0].object_controls[0][0]
                self.assertEqual((gain.parameter, gain.value), ("gain", sum(expected)))
            with self.assertRaises(ooa.ClosedError):
                reader.set_object_controls({})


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

    AdmFileTests.library = ooa.Library(args.library)
    AdmFileTests.gzip = args.gzip
    ObjectControlTests.library = AdmFileTests.library
    unittest.main(argv=[sys.argv[0]])
