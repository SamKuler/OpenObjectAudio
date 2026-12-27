# SPDX-License-Identifier: Apache-2.0
"""First-order soundfield with independent PCM, CHNA, pack and TrackUID order."""
from copy import deepcopy
import struct
from xml.etree import ElementTree as ET

from .adm_sxml import _chunk, _sxml


# ACN W,Y,Z,X. Unit impulses, left/right, up/down, front/back and mixed signs.
SAMPLES = (
    (1, 0, 0, 0), (0, 1, 0, 0), (0, 0, 1, 0), (0, 0, 0, 1),
    (1, 1, 0, 0), (1, -1, 0, 0), (1, 0, 1, 0), (1, 0, -1, 0),
    (1, 0, 0, 1), (1, 0, 0, -1),
    (-.75, .5, -.25, -.125), (0, 0, 0, 0), (.625, -.125, .375, .25),
)
TRACKS = (2, 0, 3, 1)
ROWS = (1, 3, 0, 2)
SLOTS = (3, 2, 1, 0)
UIDS = ("ATU_0000000C", "ATU_00000003", "ATU_00000012", "ATU_00000005")
COMMON = ("00040001", "00040002", "00040003", "00040004")
AUTHORED = ("00041007", "00041004", "0004100B", "00041006")


def document(*, common=False, nested=False, shared=False, timed=False, rate=48000):
    """One pack per object. In shared mode both objects use the same four tracks."""
    root = ET.Element("audioFormatExtended", version="ITU-R_BS.2076-3")
    programme = ET.SubElement(root, "audioProgramme", audioProgrammeID="APR_1001", audioProgrammeName="Impulse")
    ET.SubElement(programme, "audioContentIDRef").text = "ACO_1001"
    content = ET.SubElement(root, "audioContent", audioContentID="ACO_1001", audioContentName="Directions")
    pack_id = "AP_00040001" if common else "AP_00041001"
    for n in range(1, 3 if shared else 2):
        key = f"AO_100{n}"
        ET.SubElement(content, "audioObjectIDRef").text = key
        obj = ET.SubElement(root, "audioObject", audioObjectID=key, audioObjectName="Soundfield")
        ET.SubElement(obj, "audioPackFormatIDRef").text = pack_id
        for k in (0, 2, 1, 3):
            ET.SubElement(obj, "audioTrackUIDRef").text = UIDS[k]
    if not common:
        def pack(key):
            return ET.SubElement(root, "audioPackFormat", audioPackFormatID=key, audioPackFormatName="FOA",
                                 typeLabel="0004")

        parent = pack(pack_id)
        if nested:
            ET.SubElement(parent, "audioPackFormatIDRef").text = "AP_00041002"
            child = pack("AP_00041002")
        for k in SLOTS:
            target = child if nested and k < 2 else parent
            ET.SubElement(target, "audioChannelFormatIDRef").text = "AC_" + AUTHORED[k]
        for k, (order, degree) in enumerate(((0, 0), (1, -1), (1, 0), (1, 1))):
            channel = ET.SubElement(root, "audioChannelFormat", audioChannelFormatID="AC_" + AUTHORED[k],
                                    audioChannelFormatName=f"ACN{k}", typeLabel="0004")
            block = ET.SubElement(channel, "audioBlockFormat", audioBlockFormatID=f"AB_{AUTHORED[k]}_00000001")
            if timed:  # [0.5, 11.5) samples at 48 kHz.
                block.set("rtime", "00:00:00.00001S96000")
                block.set("duration", "00:00:00.00022S96000")
            ET.SubElement(block, "order").text = str(order)
            ET.SubElement(block, "degree").text = str(degree)
    for k in (1, 0, 3, 2):
        uid = ET.SubElement(root, "audioTrackUID", UID=UIDS[k], sampleRate=str(rate))
        if common:
            ET.SubElement(uid, "audioTrackFormatIDRef").text = f"AT_{COMMON[k]}_01"
        else:
            ET.SubElement(uid, "audioChannelFormatIDRef").text = "AC_" + AUTHORED[k]
        ET.SubElement(uid, "audioPackFormatIDRef").text = pack_id
    return root


def serial():
    frame = ET.Element("frame", version="ITU-R_BS.2125-1")
    header = ET.SubElement(frame, "frameHeader")
    ET.SubElement(header, "frameFormat", frameFormatID="FF_00000001", type="full",
                  start="00:00:00.00000", duration=f"{len(SAMPLES)}S48000")
    mapping = ET.SubElement(header, "transportTrackFormat", transportID="TP_0001", numTracks="4", numIDs="4")
    for i, k in enumerate(TRACKS, 1):
        track = ET.SubElement(mapping, "audioTrack", trackID=str(i))
        ET.SubElement(track, "audioTrackUIDRef").text = UIDS[k]
    frame.append(document())
    return frame


def timed_frame(index, clock, *, extend=False, offset=0):
    root = serial()
    header = root.find("frameHeader")
    fmt = header.find("frameFormat")
    start = index * len(SAMPLES)
    fmt.attrib.update(frameFormatID=f"FF_{index + 1:08X}", start=f"00:00:00.{start:05}S48000", timeReference=clock)
    if extend:
        header.remove(header.find("transportTrackFormat"))
        fmt.attrib.update(type="intermediate", countToFull="1")
        changes = ET.SubElement(fmt, "changedIDs")
        scene = root.find("audioFormatExtended")
        for node in list(scene):
            if node.tag == "audioChannelFormat":
                ET.SubElement(changes, "audioChannelFormatIDRef", status="changed").text = node.get("audioChannelFormatID")
            else:
                scene.remove(node)
    for block in root.iter("audioBlockFormat"):
        block.set("audioBlockFormatID", block.get("audioBlockFormatID")[:-8] + f"{index + 1:08X}")
        if clock == "local":
            block.attrib.update(lstart=f"{offset}S48000", lduration=f"{len(SAMPLES)}S48000")
        else:
            block.attrib.update(rtime=f"00:00:00.{start + offset:05}S48000", duration=f"00:00:00.{len(SAMPLES):05}S48000")
    return root


def set_gains(channel, clock, intervals):
    """Set (begin, end, gain) tuples in ticks of the given clock."""
    def time(n):
        return f"00:00:00.{n:0{len(str(clock))}}S{clock}"

    base = channel.find("audioBlockFormat")
    channel.remove(base)
    first = int(base.get("audioBlockFormatID")[-8:], 16)
    for i, (begin, end, level) in enumerate(intervals, first):
        block = deepcopy(base)
        block.attrib.update(audioBlockFormatID=f"AB_{channel.get('audioChannelFormatID')[3:]}_{i:08X}",
                            rtime=time(begin), duration=time(end - begin))
        ET.SubElement(block, "gain").text = str(level)
        channel.append(block)


def gain_blocks(rate):
    """Two instances of the same components. Endpoints are in half samples."""
    root = document(shared=True, rate=rate)
    for k, channel in enumerate(root.findall("audioChannelFormat")):
        set_gains(channel, 2 * rate, ((0, 9, (1, 2, .25, .5)[k]),
                                      (9, 17, (.5, .25, 0, 1)[k]),
                                      (19, 26, (.25, 1, 2, 0)[k])))
    return root


def independent_gains(rate):
    """Quarter-sample boundaries. X is untimed and occupies the first pack slot."""
    root = document(rate=rate)
    w, y, z, _ = root.findall("audioChannelFormat")
    set_gains(w, 4 * rate, ((0, 9, 1), (9, 11, 4), (11, 52, .25)))
    set_gains(y, 4 * rate, ((0, 17, .5), (17, 35, 2), (35, 52, .125)))
    set_gains(z, 4 * rate, ((0, 8, 1), (8, 52, .25)))
    return root


def wave(root, *, following=(), rate=48000):
    """BW64 PCM16 at quarter scale. None selects common definitions via CHNA alone."""
    chunks = _chunk(b"fmt ", struct.pack("<HHIIHH", 1, 4, rate, rate * 8, 8, 16))
    common = root is None or root.find(".//audioPackFormat") is None
    chna = bytearray(struct.pack("<HH", 4, 4))
    for k in ROWS:
        ref = f"AT_{COMMON[k]}_01" if common else f"AC_{AUTHORED[k]}_00"
        pack = b"AP_00040001" if common else b"AP_00041001"
        chna.extend(struct.pack("<H12s14s11sx", TRACKS.index(k) + 1, UIDS[k].encode(), ref.encode(), pack))
    chunks += _chunk(b"chna", chna)
    if root is not None:
        xml = ET.tostring(root)
        if root.tag == "frame":
            documents = [(len(SAMPLES), xml)] + [(len(SAMPLES), ET.tostring(frame)) for frame in following]
            chunks += _chunk(b"sxml", _sxml(16, False, False, False, None, documents))
        else:
            chunks += _chunk(b"axml", xml)
    pcm = b"".join(struct.pack("<4h", *(int(row[k] * 8192) for k in TRACKS)) for row in SAMPLES)
    pcm *= 1 + len(following)
    chunks += _chunk(b"data", pcm, extended=True)
    ds64 = struct.pack("<QQQI", 4 + 36 + len(chunks), len(pcm), len(pcm) // 8, 0)
    return struct.pack("<4sI4s", b"BW64", 0xffffffff, b"WAVE") + _chunk(b"ds64", ds64) + chunks
