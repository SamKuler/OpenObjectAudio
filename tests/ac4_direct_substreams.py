# SPDX-License-Identifier: Apache-2.0
"""One AC-4 group carrying several direct object substreams. ETSI TS 103 190-2 §§6.2.1, 6.2.2.4, 6.3.9.5."""
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

from ac4_mp4 import bits
from ac4_objects_cli import audio_data
import ac4_rate_cli as rates
import ac4_switch_cli as switching

N = 2048
CODES = {0: 0, 1: 1, 2: 2, 3: 3, 5: 4}  # Table 60 n_objects_code without LFE.


def mono(word=None, index=13):
    # One mono ASF element (§6.2.3.3, one object). word is the codebook 1
    # quad and the 8-bit reference scale. None codes a silent frame.
    if word is None:
        n = 2048 if index == 13 else rates.LENGTHS[index]
        transform = (1, 1) if n >= 1536 else (3 if n >= 768 else 2, 2)
        return bits([(0, 2), transform, (0, 6), (100, 8), (0, 1)])
    if word == 'a':
        return audio_data(1, index)  # X[1] = 8
    n = 2048 if index == 13 else rates.LENGTHS[index]
    transform = (1, 1) if n >= 1536 else (3 if n >= 768 else 2, 2)
    section = [(1, 4), (0, 5 if n >= 768 else 3)]
    return bits([(0, 2), transform, (1, 6)] + section + [(0b01010, 5), (108, 8), (0, 1)])  # X[2] = -4


SPECTRUM = {'a': [(1, 8)], 'b': [(2, -4)], None: []}


def positions(frame, objects):
    # Object k moves along its own axis: x for the first, y for the second.
    return [((7 * frame) % 63, 31) if k % 2 == 0 else (31, (9 * frame + 4) % 63) for k in range(objects)]


def oamd_data(grid, independent=True, offset=None):
    # §§6.2.2.4, 6.2.8. One update for every object, in declared order.
    fields = [(1, 1), (1, 1), (0, 2), (1, 1)]
    fields += [(0, 1)] if offset is None else [(3, 2), (offset, 5)]
    fields += [(1, 3), (0, 8)]
    for x, y in grid:
        if independent:
            fields += [(0, 1), (1, 1), (x, 6), (y, 6), (0, 5), (3, 2), (0, 1)]
        else:
            fields += [(0b0110, 4)]
    return bits(fields)


def index_bits(value):
    # index(2): 0..2 directly, 3 + variable_bits(2) above that.
    if value < 3:
        return [(value, 2)]
    rest, groups = value - 3, []
    while True:
        groups.append(rest & 3)
        rest >>= 2
        if not rest:
            break
        rest -= 1
    out = []
    for i, g in enumerate(reversed(groups)):
        out += [(g, 2), (int(i + 1 < len(groups)), 1)]
    return [(3, 2)] + out


def group_frame(seq, lanes, *, independent=True, oamd=None, oamd_independent=None, slots=None,
                index=13, rate=48000, compat=1, pres_independent=None, lfe=(), presentation=None,
                metadata=None, dialnorm=96, assignments=None):
    """lanes: (audio element, object count, b_audio_ndot) in declaration order.

    slots gives each lane's physical substream index. The presentation
    and OAMD take indices 0 and 1, the audio substreams follow.
    """
    if oamd_independent is None:
        oamd_independent = independent
    if pres_independent is None:
        pres_independent = independent
    count = sum(n for _, n, _ in lanes)
    if oamd is None:
        oamd = oamd_data(positions(seq, count), oamd_independent)
    if slots is None:
        slots = list(range(2, 2 + len(lanes)))
    if presentation is None:
        presentation = bits([(0, 1), (dialnorm, 7), (0, 1), (1, 5), (0, 4)])
    if metadata is None:
        metadata = [bits([(0, 4), (1, 7), (0, 3)])] * len(lanes)
    payloads = [None] * (1 + max(slots))
    payloads[0], payloads[1] = presentation, oamd
    for (audio, _, _), slot, md in zip(lanes, slots, metadata):
        payloads[slot] = struct.pack('>H', len(audio) << 1) + audio + md
    fs = int(rate == 48000)
    sync = (int(independent), 1)
    toc = [(2, 2), (seq, 10), (0, 1), (fs, 1), (index, 4), sync, (1, 1), (0, 2)]
    toc += [(1, 1), (2, 2), (compat, 3), (0, 1)]
    if index <= 4 or 7 <= index <= 9:
        toc += [(0, 1)]
    if 5 <= index <= 12:
        toc += [(0, 1)]
    toc += [(0, 10), (0, 1), (0, 3), (0, 2), (0, 1), (int(pres_independent), 1), (0, 2)]
    toc += group_bits(lanes, slots, 1, oamd_independent, fs, lfe, assignments)
    return packet(toc, payloads)


def group_bits(lanes, slots, oamd_slot, oamd_independent, fs, lfe=(), assignments=None):
    # ac4_substream_group_info: present, no HSF, n_lf_substreams_minus2,
    # object coded, separate OAMD substream.
    toc = [(1, 1), (0, 1)]
    toc += [(1, 1)] if len(lanes) == 1 else [(0, 1)] + index_bits(len(lanes) - 2)
    toc += [(0, 1), (1, 1), (int(oamd_independent), 1)] + index_bits(oamd_slot)
    for k, ((_, n, ndot), slot) in enumerate(zip(lanes, slots)):
        toc += [(0, 1), (CODES[n], 3)]
        toc += [(1, 1), (int(k in lfe), 1)] if assignments is None else list(assignments[k])
        toc += [(0, fs + 1), (int(ndot), 1)]
        toc += index_bits(slot)
    return toc + [(0, 1)]


def packet(toc, payloads):
    total = len(payloads)
    toc += [(total, 2)] if total < 4 else [(0, 2), ((total - 4) << 1, 3)]  # count() up to 7
    raw = bits(toc + [(len(p), 11) for p in payloads]) + b''.join(payloads)
    return b'\xac\x40' + struct.pack('>H', len(raw)) + raw


def two_programs(seq, words, *, independent=True, ids=(1, 2)):
    """ID ids[0] plays the two-substream group, ids[1] a direct pair in one substream.

    Substreams: presentations 0 and 1, the first group's OAMD 2 and audio
    3 and 4, the second group's OAMD 5 and audio 6. All at index 13, 48 kHz.
    """
    lanes = [(mono(w), 1, independent) for w in words]
    return group_and_pair(seq, independent, ids, lanes, oamd_data(positions(seq, 2), independent))


def group_and_pair(seq, independent, ids, lanes, metadata, assignments=None):
    sync = int(independent)
    toc = [(2, 2), (seq, 10), (0, 1), (1, 1), (13, 4), (sync, 1), (0, 1), (1, 1), (0, 3), (0, 1), (0, 1)]
    for p, (identifier, group) in enumerate(zip(ids, (0, 1))):
        toc += [(1, 1), (2, 2), (1, 3), (1, 1), (identifier, 2), (0, 1), (0, 10), (0, 1), (group, 3), (0, 2),
                (0, 1), (sync, 1), (p, 2)]
    toc += group_bits(lanes, [3, 4], 2, independent, 1, assignments=assignments)
    toc += group_bits([(audio_data(2, 13), 2, independent)], [6], 5, independent, 1)
    pres = bits([(0, 1), (96, 7), (0, 1), (1, 5), (0, 4)])
    md = bits([(0, 4), (1, 7), (0, 3)])
    payloads = [pres, pres, metadata]
    payloads += [struct.pack('>H', len(a) << 1) + a + md for a, _, _ in lanes]
    pair = audio_data(2, 13)
    payloads += [oamd_data([(62 - x, y) for x, y in positions(seq, 2)], independent),
                 struct.pack('>H', len(pair) << 1) + pair + md]
    return packet(toc, payloads)


def single_frame(seq, audio, *, independent=True, oamd=None, oamd_independent=None, grid=None, index=13):
    # The same object coded alone, as the reference for one lane.
    if oamd is None:
        oamd = oamd_data(grid, independent if oamd_independent is None else oamd_independent)
    return group_frame(seq, [(audio, 1, independent)], independent=independent, oamd=oamd,
                       oamd_independent=oamd_independent, index=index)


def run(tool, coded, *args, kind='ac4-objects'):
    with tempfile.TemporaryDirectory() as tmp:
        source, target = Path(tmp) / 'input', Path(tmp) / 'pcm'
        source.write_bytes(coded)
        result = subprocess.run([tool, 'decode', kind, source, target, *args], capture_output=True, text=True)
        if result.returncode:
            return None, None, result.stderr.strip()
        data = target.read_bytes()
        return json.loads(result.stdout), struct.unpack(f'<{len(data) // 4}f', data), None


def reference(words, n=N):
    # Independent cosine sums with the sine window, one coded frame each.
    return switching.reference([(n, SPECTRUM[w]) for w in words], full=n)


# Six AUs. The first object sounds in AUs 0, 3 and 4, the second starts
# in AU 1. Audio restarts at AU 3. OAMD reuses the previous update in AUs 1
# and 4, so each signal must keep its own predictor.
WORDS = (('a', None, None, 'a', 'a', None), (None, 'b', None, None, 'b', 'b'))
AUDIO_SYNC = (True, False, False, True, False, False)
OAMD_SYNC = (True, False, True, True, False, True)


def scenario(slots=None, words=WORDS, sync=AUDIO_SYNC, oamd_sync=OAMD_SYNC, index=13):
    lanes = len(words)
    out = []
    for i in range(len(sync)):
        grid = positions(i, lanes)
        coded = [(mono(w[i], index), 1, sync[i]) for w in words]
        out.append(group_frame(i, coded, independent=sync[i], oamd=oamd_data(grid, oamd_sync[i]),
                               oamd_independent=oamd_sync[i], slots=None if slots is None else slots(i),
                               index=index))
    return out


def references(words=WORDS, sync=AUDIO_SYNC, oamd_sync=OAMD_SYNC, index=13):
    # Each object coded alone with the same flags, timeline and OAMD.
    refs = []
    for k, w in enumerate(words):
        refs.append([single_frame(i, mono(w[i], index), independent=sync[i], oamd_independent=oamd_sync[i],
                                  grid=[positions(i, len(words))[k]], index=index) for i in range(len(sync))])
    return refs


def first_sample(signal, threshold=1e-6):
    return next((i for i, x in enumerate(signal) if abs(x) > threshold), None)


class DirectSubstreamsCli(unittest.TestCase):
    def decode(self, packets, *args, kind='ac4-objects', reject=False):
        report, pcm, error = run(TOOL, b''.join(packets), *args, kind=kind)
        if reject:
            self.assertIsNone(report)
            return error
        self.assertIsNone(error)
        return report, pcm

    def test_two_lanes_match_single_streams(self):
        report, pcm = self.decode(scenario())
        self.assertEqual((report['profile'], report['channels'], report['objects'], report['frames']),
                         ('ac4_direct_objects_asf', 2, 2, 6 * N))
        for k, packets in enumerate(references()):
            _, alone = self.decode(packets)
            self.assertEqual(pcm[k::2], alone)
            expected = reference(WORDS[k])
            self.assertLess(max(abs(a - b) for a, b in zip(pcm[k::2], expected)), 2e-8)
        # The pulses stay with their objects: the second one is silent
        # until the overlap of AU 1 reaches the output.
        self.assertEqual((first_sample(pcm[0::2]), first_sample(pcm[1::2])),
                         (first_sample(reference(WORDS[0])), first_sample(reference(WORDS[1]))))
        self.assertLess(first_sample(pcm[0::2]), N)
        self.assertGreaterEqual(first_sample(pcm[1::2]), N)

    def test_physical_order_follows_declaration(self):
        _, plain = self.decode(scenario())
        for slots in (lambda i: [3, 2], lambda i: [3, 2] if i >= 3 else [2, 3]):
            self.assertEqual(self.decode(scenario(slots))[1], plain)
        # A dependent substream cannot move to another slot.
        error = self.decode(scenario(lambda i: [3, 2] if i >= 2 else [2, 3]), reject=True)
        self.assertIn('unsupported AC-4 dependent substream change', error)

    def test_lane_widths_and_order(self):
        # One mono lane beside an M/S pair, in both orders, and three monos.
        a, b = mono('a'), mono('b')
        pair = audio_data(2, 13)
        expected = {'a': reference('a'), 'b': reference('b'),
                    'L': switching.reference([(N, [(1, 8), (2, -4)])], full=N),
                    'R': switching.reference([(N, [(1, 8), (2, 4)])], full=N)}
        for lanes, names in ((((a, 1), (pair, 2)), 'aLR'), (((pair, 2), (b, 1)), 'LRb'),
                             (((b, 1), (a, 1), (b, 1)), 'bab')):
            with self.subTest(names=names):
                packet = group_frame(0, [(audio, n, True) for audio, n in lanes])
                report, pcm = self.decode([packet])
                self.assertEqual(report['objects'], 3)
                for k, name in enumerate(names):
                    self.assertLess(max(abs(x - y) for x, y in zip(pcm[k::3], expected[name])), 2e-8)

    def test_resampled_clock(self):
        words = (('a', 'a', None, 'a', 'a'), (None, 'b', 'b', None, 'b'))
        sync, oamd_sync = (True, False, False, False, False), (True,) * 5
        report, pcm = self.decode(scenario(words=words, sync=sync, oamd_sync=oamd_sync, index=3))
        self.assertEqual((report['stage'], report['frames']), ('resampled_imdct', 8008))
        for k, packets in enumerate(references(words, sync, oamd_sync, index=3)):
            self.assertEqual(pcm[k::2], self.decode(packets)[1])

    def test_damaged_second_lane(self):
        packets = scenario()
        offset = sum(map(len, packets[:2]))
        lanes = [(mono('a'), 1, False), (mono('b')[:-1], 1, False)]
        damaged = group_frame(2, lanes, independent=False, oamd_independent=True)
        error = self.decode(packets[:2] + [damaged] + packets[3:], reject=True)
        self.assertEqual(error, f'byte {offset}: truncated AC-4 ASF field')
        # Damaged tool metadata in the second substream only.
        md = [bits([(0, 4), (1, 7), (0, 3)]), b'']
        damaged = group_frame(2, [(mono(None), 1, False)] * 2, independent=False, metadata=md)
        self.assertTrue(self.decode(packets[:2] + [damaged], reject=True).startswith(f'byte {offset}: '))

    def test_independence_flags(self):
        lanes = [(mono('a'), 1, True), (mono('b'), 1, True)]
        # Every substream restarts, so the global flag must be set.
        error = self.decode(scenario()[:1] + [group_frame(1, lanes, independent=False, pres_independent=True,
                                                          oamd_independent=True)], reject=True)
        self.assertIn('conflicting AC-4 I-frame flags', error)
        # A stream cannot start on a dependent second substream.
        start = group_frame(0, [lanes[0], (mono('b'), 1, False)], independent=False, pres_independent=True,
                            oamd_independent=True)
        self.assertIn('independent AC-4 start frame', self.decode([start], reject=True))

    def test_out_of_scope_diagnostics(self):
        lanes = [(mono('a'), 1, True), (mono('b'), 1, True)]
        first = group_frame(0, lanes)
        # Two declarations referring to one physical payload would duplicate
        # that signal and bind the copy to a second object's metadata.
        self.assertIn('repeated AC-4 audio substream',
                      self.decode([group_frame(0, lanes, slots=[2, 2])], reject=True))
        # b_lfe has no LFE/LFE2 identity and the output holds one LFE.
        self.assertIn('several LFE signals', self.decode([group_frame(0, lanes, lfe=(0, 1))], reject=True))
        self.assertIn('output layout change',
                      self.decode([first, group_frame(1, lanes[:1] * 3, independent=False)], reject=True))
        self.assertIn('md_compat', self.decode([group_frame(0, [(audio_data(5, 13), 5, True)] * 2)],
                                               reject=True))
        for kind in ('ac4-asf', 'ac4-ajoc-core'):
            self.assertIn('requires one local audio substream', self.decode([first], kind=kind, reject=True))


class DirectSubstreamsQmf(DirectSubstreamsCli):
    # Each object passes its own QMF analysis and synthesis bank.
    def test_qmf_lanes_match_single_streams(self):
        words = (('a', 'a', None, 'a', 'a'), (None, 'b', 'b', None, 'b'))
        sync, oamd_sync = (True, False, False, False, False), (True,) * 5
        for index, stage, frames in ((13, 'direct_qmf', 6 * N), (3, 'resampled_direct_qmf', 8008)):
            with self.subTest(index=index):
                if index == 13:
                    packets, refs = scenario(), references()
                else:
                    packets = scenario(words=words, sync=sync, oamd_sync=oamd_sync, index=3)
                    refs = references(words, sync, oamd_sync, index=3)
                report, pcm = self.decode(packets, kind='ac4-objects-qmf')
                self.assertEqual((report['stage'], report['frames'], report['objects']), (stage, frames, 2))
                for k, single in enumerate(refs):
                    self.assertEqual(pcm[k::2], self.decode(single, kind='ac4-objects-qmf')[1])


def lane_updates(block, signal, objects=2):
    # The updates of one signal, renumbered as the only object.
    return [(u.sample_offset, u.ramp_samples, u.active, u.gain, u.priority, u.x, u.y, u.z)
            for u in block.object_updates if u.signal_index == signal]


class DirectSubstreamsHost(unittest.TestCase):
    def decode(self, packets, chunk=None, **options):
        stream = b''.join(packets)
        chunks = [stream] if chunk is None else [stream[i:i+chunk] for i in range(0, len(stream), chunk)]
        with library.ac4_reader(direct_objects=True, bind_oamd=True, **options) as reader:
            return list(reader.decode(chunks))

    def require_multi_substream_group(self):
        # Two libraries with ABI 1.100 can differ here. Probe the plain
        # group only for libraries predating the capability query.
        if library.abi < (1, 103):
            try:
                self.decode(scenario()[:1])
            except ooa.Error as error:
                self.assertEqual((error.status_name, error.diagnostic['stage']), ('unsupported', 'base'))
                self.skipTest('legacy decoder accepts only one substream per group')

    def test_updates_follow_objects(self):
        self.require_multi_substream_group()
        blocks = self.decode(scenario())
        self.assertEqual([(b.channels, b.object_count, b.frames, b.channel_mode) for b in blocks],
                         [(2, 2, N, 0xffffffff)] * 6)
        for k, packets in enumerate(references()):
            alone = self.decode(packets)
            for block, single in zip(blocks, alone):
                self.assertEqual(block.pcm[k::2], single.pcm)
                self.assertEqual(lane_updates(block, k), lane_updates(single, 0))
        moves = [[(round(u.x * 62), round(u.y * 62)) for u in b.object_updates] for b in blocks]
        self.assertEqual(moves[2], [(14, 31), (31, 22)])
        self.assertEqual(moves[4], moves[3])  # Reused per object.
        self.assertEqual(self.decode(scenario(lambda i: [3, 2])), blocks)

    def test_short_buffers_reset_and_recovery(self):
        self.require_multi_substream_group()
        packets = scenario()
        blocks = self.decode(packets)
        self.assertEqual(self.decode(packets, chunk=3), blocks)
        lanes = [(mono('a'), 1, False), (mono('b')[:-1], 1, False)]
        damaged = packets[:2] + [group_frame(2, lanes, independent=False, oamd_independent=True)] + packets[3:]
        with library.ac4_reader(direct_objects=True, bind_oamd=True) as reader:
            for packet in damaged[:2]:
                reader.push(packet)
            with self.assertRaises(ooa.Error) as failed:
                reader.push(damaged[2])
            d = failed.exception.diagnostic
            self.assertEqual((failed.exception.status_name, d['stage'], d['access_unit'], d['byte']),
                             ('corrupt', 'base', 2, sum(map(len, packets[:2]))))
            reader.reset(epoch=5)
            # The next random access point continues both objects.
            recovered = list(reader.decode(damaged[3:]))
        self.assertEqual([b.pcm for b in recovered], [b.pcm for b in blocks[3:]])
        self.assertEqual([b.object_updates for b in recovered], [b.object_updates for b in blocks[3:]])
        self.assertEqual({b.epoch for b in recovered}, {5})

    def test_capability_tiers(self):
        # ABI 1.103 reports whether one group may use several substreams.
        known = library.abi >= (1, 103)
        self.assertIs(library.feature_support('ac4_direct_substreams'), True if known else None)
        tier = 'multiple' if known else 'single'
        self.assertEqual(library.ac4_direct_object_substreams(), tier)
        report = library.capability_report()
        self.assertEqual(report['ac4_direct_object_substreams'], tier)
        self.assertEqual('ac4_direct_substreams' in report['unrecognized_features'], not known)
        # Model older libraries of the same build: 1.102 knows the LFE
        # option but not the substream answer, 1.101 neither.
        for abi, tier, lfe in (((1, 102), 'single', True), ((1, 101), 'single', False),
                               ((1, 63), 'unavailable', False)):
            if abi >= library.abi:
                continue
            with self.subTest(abi=abi), patch.object(library, 'abi', abi):
                self.assertEqual(library.ac4_direct_object_substreams(), tier)
                self.assertIs(bool(library.feature_support('ac4_direct_lfe')), lfe)
                if not lfe:
                    with self.assertRaises(ooa.CapabilityError) as missing:
                        library.ac4_reader(direct_objects=True, direct_lfe=True)
                    self.assertEqual(missing.exception.feature, 'ac4_direct_lfe')

    def test_lfe_only_with_opt_in(self):
        # Multiple substreams and a coded LFE are independent capabilities.
        # With both enabled the LFE leads the signals in either coded position.
        import ac4_direct_lfe as lfe
        first = lfe.lane_frame(0, [(lfe.audio(1, 'z', 'a'), 1), (mono('b'), 1)])
        second = lfe.lane_frame(0, [(mono('a'), 1), (lfe.audio(1, 'z', 'b'), 1)], lfe_lanes=(1,))
        plain = group_frame(0, [(mono('a'), 1, True), (mono('b'), 1, True)])
        for packet in (first, second):
            with self.subTest(second=packet is second):
                with self.assertRaises(ooa.Error) as failed:
                    self.decode([packet])
                self.assertEqual(failed.exception.status_name, 'unsupported')
                self.assertEqual(failed.exception.diagnostic['stage'], 'base')
        if library.abi < (1, 102):
            with self.assertRaises(ooa.CapabilityError) as missing:
                self.decode([first], direct_lfe=True)
            self.assertEqual(missing.exception.feature, 'ac4_direct_lfe')
            self.assertFalse(missing.exception.recognized)
            return
        [block] = self.decode([first], direct_lfe=True)
        [objects] = self.decode([plain])
        self.assertTrue(block.lfe_first)
        self.assertEqual((block.channels, objects.channels), (3, 2))
        self.assertEqual(block.pcm[1::3], objects.pcm[0::2])
        self.assertEqual(block.pcm[2::3], objects.pcm[1::2])
        self.assertGreater(max(map(abs, block.pcm[0::3])), 1e-3)
        self.assertEqual(self.decode([plain], direct_lfe=True), [objects])
        if library.feature_support('ac4_direct_substreams'):
            self.assertEqual(self.decode([second], direct_lfe=True), [block])

    def test_switch_between_dual_bed_and_dynamic_pair(self):
        if not hasattr(library, "can_decode_ac4_direct_dual_lfe") or not library.can_decode_ac4_direct_dual_lfe():
            self.skipTest("requires direct AC-4 dual LFE")
        from fixtures import ac4_direct as d
        units = []
        roles = (d.bed_mask(0x20f), d.BED_CONTINUE)
        for i in range(6):
            sync = i in (0, 3)
            lanes = [(d.audio(1, 3, 13, True), 3, sync), (d.audio(4, 2, 13, True, lfe2=True), 2, sync)]
            updates = d.updates((3, 2), roles, sync, bed_lfe_lane=(0, 1))
            units.append(group_and_pair(i, sync, (1, 2), lanes, updates, roles))
        plain = dict(direct_objects=True, bind_oamd=True)
        dual = dict(plain, bind_slots=True, direct_lfe=True, direct_dual_lfe=True)
        wanted = (1, 2, 2, 1, 2, 1)
        for modes in ({1: dual, 2: plain}, {2: plain, 1: dual}):
            with library.ac4_playback(modes) as playback:
                playback.select(wanted[0])
                intervals = switched(playback, units, wanted)
            Playback.compare(self, intervals, wanted, modes, units)
            for interval in intervals:
                selected = interval.selected[0]
                if interval.selected_id == 1:
                    self.assertEqual([s.bed_role for s in selected.slots], [3, 16, 0, 1, 2, 4, 5])
                    self.assertNotEqual(selected.pcm[::7].tobytes(), selected.pcm[1::7].tobytes())
                else:
                    self.assertEqual((selected.lfe_count, selected.channels), (0, 2))

    def test_program_switch(self):
        self.require_multi_substream_group()
        units = [two_programs(i, [w[i] for w in WORDS], independent=i in (0, 3)) for i in range(6)]
        modes = {1: dict(direct_objects=True, bind_oamd=True), 2: dict(direct_objects=True, bind_oamd=True)}
        wanted = (1, 2, 2, 1, 1, 2)
        with library.ac4_playback(modes) as playback:
            out = switched(playback, [b''.join(units)], wanted)
        Playback.compare(self, out, wanted, modes, units)
        # The selected group matches the single-program stream.
        tracked = self.decode(units, presentation_id=1)
        plain = self.decode(scenario(oamd_sync=AUDIO_SYNC))
        self.assertEqual([b.pcm for b in tracked], [b.pcm for b in plain])
        self.assertEqual([b.object_updates for b in tracked], [b.object_updates for b in plain])


if __name__ == '__main__':
    if sys.argv[1] in ('cli', 'qmf'):
        TOOL = sys.argv[2]
        test = 'DirectSubstreamsCli' if sys.argv[1] == 'cli' else 'DirectSubstreamsQmf.test_qmf_lanes_match_single_streams'
        unittest.main(argv=sys.argv[:1], defaultTest=test)
    elif sys.argv[1] == 'host':
        from python_wrapper_tests import preload_sanitizer
        preload_sanitizer(sys.argv[2])
        sys.path.insert(0, sys.argv[3])
        import ooa
        library = ooa.Library(sys.argv[2])
        import ac4_playback
        from ac4_playback import Playback, switched
        ac4_playback.library, ac4_playback.ooa = library, ooa
        unittest.main(argv=sys.argv[:1], defaultTest='DirectSubstreamsHost')
    else:
        sys.exit('Expected cli STREAMS, qmf STREAMS or host LIBRARY PYTHON_DIR')
