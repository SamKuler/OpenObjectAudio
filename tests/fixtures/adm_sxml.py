# SPDX-License-Identifier: Apache-2.0
"""Two mono programmes in a 48 kHz WAVE. Track 2 moves left, right, centre."""
import gzip
import struct


def sample(track, index):
    """Distinct, exactly representable PCM at each track and sample."""
    if track == 1:
        return -(index + 1) / 256
    return (-1 if index % 2 else 1) * (index + 257) / 512


def _elements(bits):
    return "".join(f"""
    <audioProgramme audioProgrammeID="APR_100{n}" audioProgrammeName="{name}" start="00:00:00.00000">
      <audioContentIDRef>ACO_100{n}</audioContentIDRef>
    </audioProgramme>
    <audioContent audioContentID="ACO_100{n}" audioContentName="{name}">
      <audioObjectIDRef>AO_100{n}</audioObjectIDRef>
    </audioContent>
    <audioObject audioObjectID="AO_100{n}" audioObjectName="{name}">
      <audioPackFormatIDRef>AP_0003100{n}</audioPackFormatIDRef>
      <audioTrackUIDRef>ATU_0000000{n}</audioTrackUIDRef>
    </audioObject>
    <audioPackFormat audioPackFormatID="AP_0003100{n}" audioPackFormatName="{name}" typeLabel="0003">
      <audioChannelFormatIDRef>AC_0003100{n}</audioChannelFormatIDRef>
    </audioPackFormat>
    <audioTrackUID UID="ATU_0000000{n}" sampleRate="48000" bitDepth="{bits}">
      <audioChannelFormatIDRef>AC_0003100{n}</audioChannelFormatIDRef>
      <audioPackFormatIDRef>AP_0003100{n}</audioPackFormatIDRef>
    </audioTrackUID>""" for n, name in ((2, "Fixed"), (1, "Moving")))


def _channels(index=None):
    # Static ADM uses the same three positions on the programme clock.
    def block(n, i):
        time = (f'rtime="00:00:00.{i:03d}00" duration="00:00:00.00100"' if index is None
                else 'lstart="0S48000" lduration="48S48000"')
        angle = (30, -30, 0)[i] if n == 1 else 30
        return f"""
      <audioBlockFormat audioBlockFormatID="AB_0003100{n}_{i + 1:08X}" {time}>
        <position coordinate="azimuth">{angle}</position>
        <position coordinate="elevation">0</position>
        <jumpPosition>1</jumpPosition>
      </audioBlockFormat>"""

    indices = range(3) if index is None else (index,)
    return "".join(f"""
    <audioChannelFormat audioChannelFormatID="AC_0003100{n}" audioChannelFormatName="Point" typeLabel="0003">
      {''.join(block(n, i) for i in indices)}
    </audioChannelFormat>""" for n in (1, 2))


def _adm(elements):
    return f'<audioFormatExtended version="ITU-R_BS.2076-2">{elements}</audioFormatExtended>'


def _document(bits, index, part=None, *, full=False):
    frame_id = f"FF_{index + 1:08X}"
    changes = transport = elements = ""
    if part is not None:
        frame_id += f"_{part:02X}"
        attributes = 'type="divided" numMetadataChunks="2"'
    elif index == 1 and not full:
        attributes = 'type="intermediate" countToFull="1"'
        changes = """<changedIDs>
          <audioChannelFormatIDRef status="extended">AC_00031001</audioChannelFormatIDRef>
          <audioChannelFormatIDRef status="extended">AC_00031002</audioChannelFormatIDRef>
        </changedIDs>"""
    else:
        attributes = 'type="full"'
    if part == 1 or (part is None and (index != 1 or full)):
        transport = """<transportTrackFormat transportID="TP_0001" numTracks="2" numIDs="2">
          <audioTrack trackID="1"><audioTrackUIDRef>ATU_00000002</audioTrackUIDRef></audioTrack>
          <audioTrack trackID="2"><audioTrackUIDRef>ATU_00000001</audioTrackUIDRef></audioTrack>
        </transportTrackFormat>"""
        elements = _elements(bits)
    if part != 1:
        elements += _channels(index)
    return f"""<frame version="ITU-R_BS.2125-1"><frameHeader>
      <frameFormat frameFormatID="{frame_id}" {attributes} timeReference="local"
        start="00:00:00.{index:03d}00" duration="00:00:00.00100"
        flowID="6dc88b02-299d-4970-a6d6-320846c735d2">{changes}</frameFormat>
      {transport}</frameHeader>{_adm(elements)}</frame>""".encode()


def _sxml(bits, divided, compressed, alignment, edit_xml, documents):
    # BS.2088-2 §7. The byte origin is fmtType. Only outer RIFF chunks are padded.
    if documents is None:
        documents = [(48, _document(bits, i, 2 if divided else None)) for i in range(3)]
        if divided:
            documents.insert(0, (0, _document(bits, 0, 1)))
    table = bytearray(struct.pack("<I", len(documents)))
    points = []
    start = 0
    for count, xml in documents:
        if edit_xml:
            xml = edit_xml(xml)
        if not points and not compressed and len(xml) % 2 == 0:
            xml += b"\n"  # The second sub-chunk starts at an odd offset.
        if compressed:
            xml = gzip.compress(xml, mtime=0)
        points.append(struct.pack("<QQ", 10 + len(table), start))
        table += struct.pack("<II", len(xml), count) + xml
        start += count
    payload = struct.pack("<HQ", compressed, len(table)) + table
    if alignment:
        selected = [points[0]] if divided else [points[0], points[-1]]
        payload += struct.pack("<I", len(selected)) + b"".join(selected)
    return payload


def _chunk(name, payload, extended=False):
    size = 0xffffffff if extended else len(payload)
    return struct.pack("<4sI", name, size) + payload + b"\0" * (len(payload) % 2)


def wave(container="BW64", bits=24, *, compressed=False, divided=False, chna=True, carrier="sxml", alignment=True,
         edit_xml=None, static=None, documents=None):
    """144 samples per channel. Use 16/24 for signed integer PCM, 32 for IEEE float."""
    stride = 2 * (bits // 8)
    fmt = struct.pack("<HHIIHH", 3 if bits == 32 else 1, 2, 48000, 48000 * stride, stride, bits)
    chunks = _chunk(b"fmt ", fmt)
    if chna:
        rows = b"".join(struct.pack("<H12s14s11sx", 3 - n, f"ATU_0000000{n}".encode(),
                                    f"AC_0003100{n}_00".encode(), f"AP_0003100{n}".encode()) for n in (2, 1))
        chunks += _chunk(b"chna", struct.pack("<HH", 2, 2) + rows)
    if carrier == "sxml":
        xml = _sxml(bits, divided, compressed, alignment, edit_xml, documents)
    else:
        xml = _adm(_elements(bits) + _channels()).encode()
        if edit_xml:
            xml = edit_xml(xml)
        if carrier == "bxml":
            xml = struct.pack("<H", compressed) + (gzip.compress(xml, mtime=0) if compressed else xml)
    # RF64 resolves both the audio and metadata lengths through ds64.
    metadata = _chunk(carrier.encode(), xml, extended=container == "RF64")
    if static:
        archive = _adm(_elements(bits) + _channels()).replace("Moving", "Archive").encode()
        archive = archive.replace(b'>-30<', b'>30<').replace(b'azimuth">0<', b'azimuth">30<')
        metadata += _chunk(static.encode(), (b"\0\0" if static == "bxml" else b"") + archive)
    values = (sample(track, i) for i in range(144) for track in (1, 2))
    if bits == 32:
        pcm = struct.pack("<288f", *values)
    else:
        pcm = b"".join(int(x * (1 << (bits - 1))).to_bytes(bits // 8, "little", signed=True) for x in values)
    if container == "RIFF":
        return _chunk(b"RIFF", b"WAVE" + chunks + metadata + _chunk(b"data", pcm))
    # Exercise both legal orders of XML and PCM.
    chunks += _chunk(b"data", pcm, extended=True) + metadata
    entry = struct.pack("<4sQ", carrier.encode(), len(xml)) if container == "RF64" else b""
    ds64 = struct.pack("<QQQI", 4 + 36 + len(entry) + len(chunks), len(pcm), 144, bool(entry)) + entry
    return struct.pack("<4sI4s", container.encode(), 0xffffffff, b"WAVE") + _chunk(b"ds64", ds64) + chunks


def multi_transport(**kwargs):
    """Two descriptions of different physical track orders, sharing the same UIDs."""
    kwargs.setdefault("chna", False)
    edit = kwargs.pop("edit_xml", None)

    def add_mapping(xml):
        start = xml.find(b"<transportTrackFormat ")
        if start >= 0:
            end = xml.index(b"</transportTrackFormat>", start) + len(b"</transportTrackFormat>")
            main = xml[start:end].replace(b'TP_0001"', b'TP_0001" transportName="Main"')
            alternate = main.replace(b"TP_0001", b"TP_0002").replace(b"Main", b"Alternate")
            alternate = alternate.replace(b'trackID="1"', b'trackID="X"').replace(
                b'trackID="2"', b'trackID="1"').replace(b'trackID="X"', b'trackID="2"')
            xml = xml[:start] + alternate + main + xml[end:]
        return edit(xml) if edit else xml

    return wave(edit_xml=add_mapping, **kwargs)


if __name__ == "__main__":
    import argparse
    from pathlib import Path

    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("single", type=Path, nargs="?")
    parser.add_argument("--multi", type=Path)
    args = parser.parse_args()
    if args.single:
        args.single.write_bytes(wave())
    if args.multi:
        args.multi.write_bytes(multi_transport())
