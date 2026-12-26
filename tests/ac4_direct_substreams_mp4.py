# SPDX-License-Identifier: Apache-2.0
"""Direct object substreams of one AC-4 group in fragments, MP4 and fragmented MP4.

ETSI TS 103 190-2 §§5.1.3, 6.2.1, 6.3.9.5 and Annex E.10–11. All vectors are
self-authored. The two-lane signals and positions are those of
ac4_direct_substreams.py, so each lane has a single-object reference.
"""
from struct import pack
import sys
import unittest

import ac4_direct_substreams as d
from ac4_hfr_movie import track
from ac4_mp4 import bits, dsi_v1, movie
from ac4_rate_cli import TICKS
from coded_mp4_fixture import box, full, words
from fixtures.ac4_hfr import RATES

PRESENTATION = bits([(0, 1), (96, 7), (0, 1), (1, 5), (0, 4)])
METADATA = bits([(0, 4), (1, 7), (0, 3)])
CODED = ('--coded-stream', '1')
MOVIE = (*CODED, '--timeline', 'movie')
CONTAINERS = ((3, 1), (8, 2), (11, 4))  # Codec index 3 (29.97 fps) as 1, 2 and 4 transmissions.


def default_cuts(payload, fraction, role):
    # F-1 cut points. The first lane splits its audio_size field, the
    # second starts with an empty slice and OAMD uses its own boundaries.
    n = len(payload)
    if fraction == 1:
        return ()
    if role == 'presentation':
        return (n,) * (fraction - 1)
    if role == 'oamd':
        return (n // 2,) if fraction == 2 else (0, 1, n)
    if role == 0:
        return (1,) if fraction == 2 else (1, n // 2, n // 2)
    return (0,) if fraction == 2 else (0, n // 3, 2 * n // 3)


def transmissions(seq, lanes, index, fraction, *, independent, oamd, oamd_independent, slots=None,
                  cuts=None, next_seq=None, compat=1, lfe=(), assignments=None):
    """F AC40 frames carrying one coded frame of a direct object group.

    lanes: (audio element, object count, b_audio_ndot) in declaration order.
    slots: physical substream index of each lane (presentation 0, OAMD 1).
    cuts: physical index -> F-1 byte positions, replacing the defaults.
    """
    if slots is None:
        slots = list(range(2, 2 + len(lanes)))
    payloads = [None] * (2 + len(lanes))
    payloads[0], payloads[1] = PRESENTATION, oamd
    roles = {0: 'presentation', 1: 'oamd'}
    for k, ((audio, _, _), slot) in enumerate(zip(lanes, slots)):
        payloads[slot] = pack('>H', len(audio) << 1) + audio + METADATA
        roles[slot] = k
    pieces = []
    for i, data in enumerate(payloads):
        points = (0, *(cuts or {}).get(i, default_cuts(data, fraction, roles[i])), len(data))
        assert len(points) == fraction + 1 and sorted(points) == list(points)
        pieces.append([data[a:b] for a, b in zip(points, points[1:])])
    frames = []
    for phase in range(fraction):
        first = phase == 0
        toc = [(2, 2), (seq, 10), (0, 1), (1, 1), (index, 4), (int(first and independent), 1), (1, 1), (0, 2)]
        toc += [(1, 1), (2, 2), (compat, 3), (0, 1)]
        if index <= 4 or 7 <= index <= 9:
            toc += [(0, 1)]  # No frame rate multiplication.
        if 5 <= index <= 12:
            toc += [(int(fraction > 1), 1)]
            if fraction > 1 and index >= 10:
                toc += [(int(fraction == 4), 1)]
        toc += [(0, 10), (0, 1), (0, 3), (0, 2), (0, 1), (int(first and independent), 1), (0, 2)]
        toc += d.group_bits([(a, n, first and ndot) for a, n, ndot in lanes], slots, 1,
                            first and oamd_independent, 1, lfe, assignments)
        frames.append(d.packet(toc, [p[phase] for p in pieces]))
        seq = next_seq if first and next_seq is not None else seq % 1020 + 1
    return tuple(frames)


def units(index, fraction, *, slots=None, words=d.WORDS, sync=d.AUDIO_SYNC, oamd_sync=d.OAMD_SYNC, cuts=None,
          counters=None):
    """One tuple of F transmission frames per coded frame of the A1 scenario.

    counters gives the coded frame counter of each unit (default 0, 1, 2, ...).
    """
    audio_index = RATES[index, fraction] if fraction > 1 else index
    out = []
    for i in range(len(sync)):
        lanes = [(d.mono(w[i], audio_index), 1, sync[i]) for w in words]
        seq = (i if counters is None else counters[i]) * fraction
        out.append(transmissions(seq, lanes, index, fraction, independent=sync[i],
                                 oamd=d.oamd_data(d.positions(i, len(words)), oamd_sync[i]),
                                 oamd_independent=oamd_sync[i], cuts=cuts,
                                 slots=None if slots is None else slots(i)))
    return out


def flat(groups):
    return [p for g in groups for p in g]


def group_dsi(index, fraction, entries=((0, None, 0b0100),) * 2, count=None, stereo=False, compat=1):
    """Part 2 E.10.1/E.11.1 for one object-coded group.

    entries: (dsi_sf_multiplier, upmix objects for A-JOC or None, object
    composition bits bed/dynamic/ISF/reserved) per substream.
    """
    fields = [(31, 5), (compat, 3), (0, 1), (0, 2), (fraction // 2, 2), (0, 15), (int(stereo), 1)]
    if stereo:
        fields += [(1, 5), (1, 24)]  # L/R presentation with two object-coded substreams.
    fields += [(0, 2)]  # b_presentation_core_differs, b_presentation_filter
    fields += [(4, 3), (len(entries) if count is None else count, 8)]
    for shift, upmix, composition in entries:
        fields += [(shift, 2), (0, 1)]
        fields += [(0, 1)] if upmix is None else [(1, 1), (1, 1), (upmix - 1, 6)]
        fields += [(composition, 4)]
    body = bits(fields + [(0, 5)])
    return dsi_v1(index, presentations=[bytes([1, len(body)]) + body])


def fragmented(parts, index, fraction, *, splits, origin=0, dsi=None, edits=()):
    """Several movie fragments. splits lists the first sample of each moof after the first."""
    ticks = TICKS[index]
    scale, delta = (240000, ticks) if ticks % 5 else (48000, ticks // 5)
    head, _ = movie([p[4:] for p in parts], [delta] * len(parts), scale=scale, movie_scale=240000,
                    dsi=dsi or group_dsi(index, fraction), start=origin, edits=list(edits), edit_version=1)
    head = head[:head.index(b'moof') - 4]
    bounds = [0, *splits, len(parts)]
    out = head
    for number, (a, b) in enumerate(zip(bounds, bounds[1:]), 1):
        samples = [p[4:] for p in parts[a:b]]
        sync = [bool(p[6] & 0x20) for p in parts[a:b]]

        def moof(offset):
            frag = full(b'tfhd', words(7), 0x20000) + full(b'tfdt', pack('>Q', origin + a * delta), 1 << 24)
            run = words(len(samples), offset)
            for sample, key in zip(samples, sync):
                run += words(delta, len(sample), 0 if key else 0x10000)
            return box(b'moof', full(b'mfhd', words(number)) + box(b'traf', frag + full(b'trun', run, 0x701)))

        out += moof(len(moof(0)) + 8) + box(b'mdat', b''.join(samples))
    return out


def first_sample(signal):
    return d.first_sample(signal)


class Base(unittest.TestCase):
    kind = 'ac4-objects'

    def decode(self, data, *args, kind=None, reject=False):
        report, pcm, error = d.run(TOOL, data, *args, kind=kind or self.kind)
        if reject:
            self.assertIsNone(report, 'expected a rejection')
            return error
        self.assertIsNone(error)
        return report, pcm


class FragmentedLanes(Base):
    def test_all_fractions_match_whole_frames(self):
        # Table 18: every transmission/codec index pair, two lanes cut on
        # different boundaries. Each lane equals its single-object stream.
        for (index, fraction), audio in RATES.items():
            with self.subTest(index=index, fraction=fraction):
                report, pcm = self.decode(b''.join(flat(units(index, fraction))))
                whole, expected = self.decode(b''.join(d.scenario(index=audio)))
                self.assertEqual((report['objects'], report['rate_fraction'], report['transmission_frames'],
                                  report['access_units'], report['audio_frame_rate_index']),
                                 (2, fraction, 6 * fraction, 6, audio))
                self.assertEqual(report['frames'], whole['frames'])
                self.assertEqual(pcm, expected)
                for k, refs in enumerate(d.references(index=audio)):
                    self.assertEqual(pcm[k::2], self.decode(b''.join(refs))[1])
                self.assertLess(first_sample(pcm[0::2]), first_sample(pcm[1::2]))

    def test_physical_slots(self):
        plain = self.decode(b''.join(flat(units(11, 4))))[1]
        for slots in (lambda i: [3, 2], lambda i: [3, 2] if i >= 3 else [2, 3]):
            self.assertEqual(self.decode(b''.join(flat(units(11, 4, slots=slots))))[1], plain)
        # A dependent unit cannot move a lane.
        error = self.decode(b''.join(flat(units(11, 4, slots=lambda i: [3, 2] if i >= 2 else [2, 3]))),
                            reject=True)
        self.assertIn('unsupported AC-4 dependent substream change', error)
        # Nor can a continuation transmission.
        groups = units(11, 4)
        swapped = units(11, 4, slots=lambda i: [3, 2])
        mixed = flat(groups[:3]) + list(groups[3][:2]) + list(swapped[3][2:]) + flat(groups[4:])
        # Errors inside a unit point at the first transmission of its coded frame.
        offset = sum(map(len, flat(groups[:3])))
        self.assertEqual(self.decode(b''.join(mixed), reject=True),
                         f'byte {offset}: missing or misaligned AC-4 audio fragment')

    def test_missing_and_damaged_fragments(self):
        groups = units(8, 2)
        packets = flat(groups)
        # Drop the second transmission of coded frame 2. The error points
        # at the first transmission of the incomplete coded frame.
        offset = sum(map(len, packets[:4]))
        error = self.decode(b''.join(packets[:5] + packets[6:]), reject=True)
        self.assertEqual(error, f'byte {offset}: discontinuous AC-4 fragment sequence')
        # Truncate the second lane of coded frame 2 inside its last slice.
        lanes = [(d.mono('a', 3), 1, False), (d.mono('b', 3)[:-1], 1, False)]
        damaged = transmissions(4, lanes, 8, 2, independent=False, oamd=d.oamd_data(d.positions(2, 2), True),
                                oamd_independent=True)
        offset = sum(map(len, packets[:4]))
        error = self.decode(b''.join(packets[:4] + list(damaged) + packets[6:]), reject=True)
        self.assertEqual(error, f'byte {offset}: truncated AC-4 ASF field')
        # A stream that ends inside a unit.
        self.assertIn('truncated AC-4 audio fragment sequence', self.decode(b''.join(packets[:-1]), reject=True))

    def test_splice_restarts_every_lane(self):
        # Counter 0 at coded frame 3 restarts every lane. §5.11 clocks a
        # fragmented splice per transmission frame, so the reference for
        # each lane is the same object alone in the same fragments.
        counters = (0, 1, 2, 0, 1, 2)
        for index, fraction in ((3, 1), (8, 2), (11, 4)):
            with self.subTest(index=index):
                pcm = self.decode(b''.join(flat(units(index, fraction, counters=counters))))[1]
                self.assertNotEqual(pcm, self.decode(b''.join(flat(units(index, fraction))))[1])
                for k in range(2):
                    alone = units(index, fraction, words=d.WORDS[k:k + 1], counters=counters)
                    self.assertTrue(pcm[k::2] == self.decode(b''.join(flat(alone)))[1])

    def test_out_of_scope_stays_explicit(self):
        # Two LFE signals stay refused when fragmented, before assembly.
        lanes = [(d.mono('a', 3), 1, True), (d.mono('b', 3), 1, True)]
        group = transmissions(0, lanes, 8, 2, independent=True, oamd=d.oamd_data(d.positions(0, 2)),
                              oamd_independent=True, lfe=(0, 1))
        self.assertIn('several LFE signals', self.decode(b''.join(group), reject=True))


class ContainerLanes(Base):
    def raw(self, index, fraction):
        return self.decode(b''.join(flat(units(index, fraction))))

    def test_plain_and_fragmented_mp4(self):
        for index, fraction in CONTAINERS:
            parts = flat(units(index, fraction))
            ref, pcm = self.raw(index, fraction)
            for name, data in (('mp4', track(parts, index, fraction, dsi=group_dsi(index, fraction))),
                               ('fmp4', track(parts, index, fraction, start=2**33 + 5,
                                              dsi=group_dsi(index, fraction))),
                               ('fmp4-2', fragmented(parts, index, fraction, splits=[3 * fraction],
                                                     origin=7 * TICKS[index]))):
                with self.subTest(index=index, fraction=fraction, container=name):
                    report, out = self.decode(data, *CODED)
                    self.assertEqual(out, pcm)
                    self.assertEqual((report['frames'], report['objects'], report.get('rate_fraction', 1),
                                      report.get('transmission_frames', 6)), (ref['frames'], 2, fraction, 6 * fraction))

    def test_movie_trim_matches_raw_slice(self):
        # One edit from inside coded frame 0 to inside coded frame 3,
        # both boundaries away from transmission boundaries.
        s0, length = 1234, 4567
        for index, fraction in CONTAINERS:
            parts = flat(units(index, fraction))
            _, pcm = self.raw(index, fraction)
            origin = 11 * TICKS[index]
            media = 5 * s0 if TICKS[index] % 5 else s0
            for name, data in (
                ('mp4', track(parts, index, fraction, edits=[(5 * length, media)], movie_scale=240000,
                              dsi=group_dsi(index, fraction))),
                ('fmp4', fragmented(parts, index, fraction, splits=[3 * fraction], origin=origin,
                                    edits=[(5 * length, origin + media)])),
            ):
                with self.subTest(index=index, fraction=fraction, container=name):
                    report, out = self.decode(data, *MOVIE)
                    self.assertEqual((report['frames'], len(out)), (length, 2 * length))
                    self.assertEqual(out, pcm[2 * s0:2 * (s0 + length)])
                    self.assertEqual(report.get('transmission_frames', 6), 6 * fraction)

    def test_dsi_describes_every_lane(self):
        good = ((0, None, 0b0100),) * 2
        wrong = {
            'stereo presentation': (dict(stereo=True), 'AC-4 presentation channel mode disagrees with dac4'),
            'width': (dict(count=1), 'AC-4 group width disagrees with dac4'),
            'second rate': (dict(entries=(good[0], (1, None, 0b0100))),
                            'AC-4 substream sampling rate disagrees with dac4'),
            'second A-JOC': (dict(entries=(good[0], (0, 1, 0b0100))), 'AC-4 substream coding disagrees with dac4'),
            'second bed': (dict(entries=(good[0], (0, None, 0b1000))), 'AC-4 substream coding disagrees with dac4'),
            'second bed and dynamic': (dict(entries=(good[0], (0, None, 0b1100))),
                                       'AC-4 substream coding disagrees with dac4'),
            'second ISF': (dict(entries=(good[0], (0, None, 0b0110))), 'AC-4 substream coding disagrees with dac4'),
            'first bed': (dict(entries=((0, None, 0b1000), good[1])), 'AC-4 substream coding disagrees with dac4'),
        }
        for index, fraction in ((3, 1), (11, 4)):
            parts = flat(units(index, fraction))
            for storage in (None, 2**33):
                self.decode(track(parts, index, fraction, start=storage, dsi=group_dsi(index, fraction, good)),
                            *CODED)
                for name, (options, message) in wrong.items():
                    with self.subTest(index=index, storage=storage, wrong=name):
                        data = track(parts, index, fraction, start=storage, dsi=group_dsi(index, fraction, **options))
                        self.assertIn(message, self.decode(data, *CODED, reject=True))


class QmfLanes(Base):
    kind = 'ac4-objects-qmf'

    def test_wide_isf_group_across_movie_fragments(self):
        from fixtures.ac4_wide import direct, isf_slots

        # Six full-band substreams plus presentation and OAMD. Each
        # audio frame crosses four transmissions. Start a new fragment
        # on the independent AU with the changed physical slot order.
        parts = flat(direct(i, index=11, fraction=4) for i in range(3))
        dsi = group_dsi(11, 4, entries=((0, None, 0b0010),)*6, compat=7)
        declared = ('--assignment', 'declared')
        raw = b''.join(direct(i, index=3) for i in range(3))
        report, pcm = self.decode(raw, *declared)
        self.assertEqual((report['channels'], report['frames'], report['wide_objects']), (30, 4804, True))
        slots = [dict(kind='isf', format=5, ring='MULZ'[ring], number=k) for ring, k in isf_slots()]
        self.assertEqual(report['slot_ranges'], [dict(first_frame=0, frames=4804, slots=slots)])
        for data in (track(parts, 11, 4, dsi=dsi),
                     fragmented(parts, 11, 4, splits=[8], origin=2**37+88, dsi=dsi)):
            info, actual = self.decode(data, *declared, *MOVIE)
            self.assertEqual(info['slot_ranges'], report['slot_ranges'])
            self.assertEqual(actual, pcm)

    def test_qmf_fractions(self):
        for index, fraction in ((8, 2), (11, 4), (12, 2)):
            audio = RATES[index, fraction]
            with self.subTest(index=index, fraction=fraction):
                report, pcm = self.decode(b''.join(flat(units(index, fraction))))
                whole, expected = self.decode(b''.join(d.scenario(index=audio)))
                self.assertEqual(pcm, expected)
                self.assertEqual((report['stage'], report['frames'], report['rate_fraction']),
                                 (whole['stage'], whole['frames'], fraction))
        parts = flat(units(11, 4))
        report, out = self.decode(fragmented(parts, 11, 4, splits=[12]), *CODED)
        self.assertEqual(out, self.decode(b''.join(parts))[1])


def lane_updates(block, signal):
    return [(u.sample_offset, u.ramp_samples, u.active, u.gain, u.priority, u.x, u.y, u.z)
            for u in block.object_updates if u.signal_index == signal]


class HostLanes(unittest.TestCase):
    def decode(self, packets, *, raw=False, chunk=7, **options):
        with library.ac4_reader(direct_objects=True, bind_oamd=True, hfr=True,
                                input_mode='access_unit' if raw else 'byte_stream', **options) as reader:
            if raw:
                return list(reader.decode(p[4:] for p in packets))
            data = b''.join(packets)
            return list(reader.decode(data[i:i + chunk] for i in range(0, len(data), chunk)))

    def whole(self, audio):
        with library.ac4_reader(direct_objects=True, bind_oamd=True) as reader:
            return list(reader.decode([b''.join(d.scenario(index=audio))]))

    def test_blocks_updates_and_samples(self):
        for index, fraction in ((8, 2), (11, 4)):
            audio = RATES[index, fraction]
            expected = self.whole(audio)
            for raw in (False, True):
                with self.subTest(index=index, raw=raw):
                    blocks = self.decode(flat(units(index, fraction)), raw=raw)
                    self.assertEqual(len(blocks), 6)
                    for i, (block, ref) in enumerate(zip(blocks, expected)):
                        self.assertEqual((block.channels, block.object_count, block.rate_fraction,
                                          block.access_unit), (2, 2, fraction, i * fraction))
                        self.assertEqual((block.start_sample, block.frames), (ref.start_sample, ref.frames))
                        self.assertEqual(block.pcm, ref.pcm)
                        self.assertEqual(block.object_updates, ref.object_updates)
            # Each signal keeps the updates of its single-object stream.
            for k, refs in enumerate(d.references(index=audio)):
                with library.ac4_reader(direct_objects=True, bind_oamd=True) as reader:
                    alone = list(reader.decode([b''.join(refs)]))
                for block, single in zip(blocks, alone):
                    self.assertEqual(block.pcm[k::2], single.pcm)
                    self.assertEqual(lane_updates(block, k), lane_updates(single, 0))

    def test_reset_inside_unit_and_recovery(self):
        # A reset inside a unit equals a fresh start at the next I-frame.
        groups = units(11, 4)
        packets = flat(groups)
        fresh = self.decode(flat(groups[3:]))
        with library.ac4_reader(direct_objects=True, bind_oamd=True, hfr=True) as reader:
            # Stop after two of the four transmissions of coded frame 1.
            for p in packets[:6]:
                reader.push(p)
            reader.reset(epoch=3)
            recovered = list(reader.decode(flat(groups[3:])))
        self.assertEqual(len(recovered), 3)
        self.assertEqual([b.pcm for b in recovered], [b.pcm for b in fresh])
        self.assertEqual([b.object_updates for b in recovered], [b.object_updates for b in fresh])
        self.assertEqual({b.epoch for b in recovered}, {3})

    def test_missing_fragment_diagnostic_and_recovery(self):
        groups = units(11, 4)
        packets = flat(groups)
        fresh = self.decode(flat(groups[3:]))
        broken = packets[:9] + packets[10:]  # Coded frame 2 loses its second transmission.
        with library.ac4_reader(direct_objects=True, bind_oamd=True, hfr=True) as reader:
            for p in broken[:9]:
                reader.push(p)
            with self.assertRaises(ooa.Error) as failed:
                reader.push(broken[9])
            diagnostic = failed.exception.diagnostic
            self.failure = (failed.exception.status_name, diagnostic['stage'], diagnostic['access_unit'],
                            diagnostic['byte'])
            # The diagnostic names the first transmission of the incomplete coded frame.
            self.assertEqual(self.failure, ('corrupt', 'base', 8, sum(map(len, packets[:8]))))
            reader.reset(epoch=4)
            recovered = list(reader.decode(flat(groups[3:])))
        self.assertEqual([b.pcm for b in recovered], [b.pcm for b in fresh])
        self.assertEqual([b.object_updates for b in recovered], [b.object_updates for b in fresh])


if __name__ == '__main__':
    mode = sys.argv[1] if len(sys.argv) > 1 else ''
    if mode in ('cli', 'qmf'):
        TOOL = sys.argv[2]
        d.TOOL = TOOL
        tests = 'FragmentedLanes ContainerLanes' if mode == 'cli' else 'QmfLanes'
        unittest.main(argv=sys.argv[:1] + tests.split())
    elif mode == 'host':
        from python_wrapper_tests import preload_sanitizer
        preload_sanitizer(sys.argv[2])
        sys.path.insert(0, sys.argv[3])
        import ooa
        library = ooa.Library(sys.argv[2])
        unittest.main(argv=sys.argv[:1], defaultTest='HostLanes')
    else:
        sys.exit('Expected cli STREAMS, qmf STREAMS or host LIBRARY PYTHON_DIR')
