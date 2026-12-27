# SPDX-License-Identifier: Apache-2.0
"""AC-4 A-JOC group timing, ETSI TS 103 190-2 §§4.8.3.4.2, 5.9.2 and 6.3.4."""
import sys
import unittest

from ac4_ajoc_cli import AjocFile
from ac4_mp4 import bits
from ac4_precision import move, point
from ac4_surround_cli import SPEAKERS
from fixtures.ac4_adaptive import bed_code, position, timing
from fixtures.ac4_group_timing import group, packet


# Explicit timings include the presence bit. With no individual Full
# timing, the next bit selects either the group or the Core schedule.
DMX_GROUP = [(0, 1)]
UMX_GROUP = [(0, 2)]
UMX_DMX = [(1, 2)]
GROUP = timing(9, (0, 0), (3, 1))
CORE = timing(17, (1, 2))
FULL = timing(5, (8, 0))
GROUP_TIMES = [(9, 0), (105, 512)]
CORE_TIMES = [(49, 1536)]
FULL_TIMES = [(261, 0)]
DOWN = (11, 27)
UP = (49, 34, 22)


def properties(xs, lfe=False, *, twice=False):
    # Object-major. The second update moves every point one grid step.
    fields = [(2, 3)] * lfe * (1 + twice)
    for x in xs:
        fields += position(x)
        if twice:
            fields += move(1, 0, 0)
    return fields


def decode(mode, *units, **options):
    raw = b''.join(units)
    with library.ac4_reader(ajoc=mode, **options) as reader:
        return list(reader.decode(raw[i:i+7] for i in range(0, len(raw), 7)))


class GroupTiming(AjocFile):
    def check_updates(self, block, xs, times, lfe=False):
        width = len(xs) + lfe
        self.assertTrue(block.oamd_bound)
        self.assertEqual((block.channels, block.object_count, block.lfe_first), (width, width, lfe))
        self.assertEqual([(u.signal_index, u.sample_offset, u.ramp_samples) for u in block.object_updates],
                         [(j, t, r) for t, r in times for j in range(width)])
        self.assertTrue(all(u.active and u.gain == 1 for u in block.object_updates))
        self.assertEqual([(u.x, u.y, u.z) for u in block.object_updates if u.signal_index >= lfe],
                         [((x+i)/62, 34/62, .2) for i in range(len(times)) for x in xs])

    def check_pcm(self, mode, external, inline, *, cli=False):
        block, = decode(mode, external)
        reference, = decode(mode, inline)
        self.assertEqual((block.start_sample, block.frames, block.sample_rate), (0, 2048, 48000))
        self.assertEqual(block.pcm, reference.pcm)
        self.assertEqual(block.object_updates, reference.object_updates)
        self.assertTrue(all(any(block.pcm[ch::block.channels]) for ch in range(block.channels)))
        if cli and self.tool:
            kind = 'ac4-ajoc-' + mode.replace('_', '-')
            self.assertEqual(self.run_file(external, kind=kind), self.run_file(inline, kind=kind))
        return block

    def test_static_bed_and_reconstructed_signals(self):
        for lfe in (False, True):
            props = properties(UP, lfe, twice=True)
            external = packet(0, UMX_GROUP + props, lfe=lfe, oamd=group(GROUP, common=True))
            inline = packet(0, GROUP + props, lfe=lfe)
            bed = self.check_pcm('core', external, inline)
            self.assertEqual((bed.speakers, bed.oamd_bound, bed.object_updates), (SPEAKERS[3+lfe], False, ()))
            for mode in (('wet',) if lfe else ('objects', 'wet')):
                with self.subTest(mode=mode, lfe=lfe):
                    block = self.check_pcm(mode, external, inline, cli=True)
                    self.check_updates(block, UP, GROUP_TIMES, lfe)
        self.assertTrue(library.capabilities()['ac4_ajoc_group_timing'])

    def test_adaptive_timing_sources(self):
        # The DMX and UMX object counts and positions stay distinct even
        # when one schedule supplies both sides.
        shared, core, full = (GROUP, GROUP_TIMES), (CORE, CORE_TIMES), (FULL, FULL_TIMES)
        for down, up, (dref, dt), (uref, ut) in (
                (DMX_GROUP, UMX_GROUP, shared, shared),
                (DMX_GROUP, UMX_DMX, shared, shared),
                (DMX_GROUP, FULL, shared, full),
                (CORE, UMX_GROUP, core, shared),
                (CORE, UMX_DMX, core, core),
                (CORE, FULL, core, full)):
            for lfe in (False, True):
                d = properties(DOWN, lfe, twice=len(dt) == 2)
                u = properties(UP, lfe, twice=len(ut) == 2)
                external = packet(0, up + u, dmx=down + d, lfe=lfe, oamd=group(GROUP))
                inline = packet(0, uref + u, dmx=dref + d, lfe=lfe)
                for mode, xs, times in (('adaptive_core', DOWN, dt), ('adaptive', UP, ut)):
                    with self.subTest(mode=mode, down=down, up=up, lfe=lfe):
                        block = self.check_pcm(mode, external, inline, cli=up == UMX_GROUP and down == DMX_GROUP)
                        self.check_updates(block, xs, times, lfe)

    def test_dependency_bits_and_zero_updates(self):
        # At 120000/1001 fps only the third AU includes sample 400.
        # Its independent OAMD accompanies audio carrying position deltas.
        # In the fourth AU only audio is independent and sends absolute positions.
        units = [
            packet(0, UMX_DMX + properties(UP, twice=True), dmx=DMX_GROUP + properties(DOWN, twice=True),
                   oamd=group(GROUP), index=11),
            packet(1, UMX_DMX, dmx=DMX_GROUP, oamd=group(timing(0)), index=11),
            packet(2, UMX_GROUP + move(-2, 0, 0)*3, dmx=DMX_GROUP + move(2, 0, 0)*2,
                   oamd=group(timing(16, (12, 1))), index=11),
            packet(3, UMX_GROUP + properties(UP), dmx=DMX_GROUP + properties(DOWN),
                   oamd=group(CORE), index=11, audio_independent=True, oamd_independent=False),
        ]
        for mode, xs, shift in (('adaptive_core', DOWN, 3), ('adaptive', UP, -1)):
            with self.subTest(mode=mode):
                blocks = decode(mode, *units)
                self.assertEqual([(b.start_sample, b.frames) for b in blocks],
                                 [(0, 400), (400, 400), (800, 401), (1201, 400)])
                self.check_updates(blocks[0], xs, GROUP_TIMES)
                self.check_updates(blocks[1], xs, [])
                self.check_updates(blocks[2], [x+shift for x in xs], [(400, 512)])
                self.check_updates(blocks[3], xs, CORE_TIMES)

    def test_speaker_envelope(self):
        if not library.can_render_adm_allocentric():
            self.skipTest('Requires the allocentric renderer')
        from ooa.ac4_scene import render_objects

        # Tables 93–95. Offset code 11 adds 24 samples. Rise from sample
        # 56 over 73 samples, fall from 344 using ramp table entry 7.
        clock = [(1, 1), (0b1011, 4), (2, 3), (1, 6), (6, 3), (73, 11), (10, 6), (7, 3), (7, 4)]
        off = [(2, 2)]
        lfe = [(2, 3)] + off
        down = DMX_GROUP + lfe + point(0, 0, 0) + off + point(62, 0, 0) + off
        up = UMX_DMX + lfe + point(62, 0, 0) + off*3 + point(0, 62, 15) + off
        unit = packet(0, up, dmx=down, lfe=True, oamd=group(clock))
        for mode, routes in (('adaptive_core', {3: 0, 0: 1, 1: 2}), ('adaptive', {3: 0, 1: 1, 8: 3})):
            block, = decode(mode, unit)
            output, = render_objects(library, [block], layout='5.1.4')
            self.assertEqual((output.sample_count, len(output.planes)), (2048, 10))
            for ch, plane in enumerate(output.planes):
                if ch not in routes:
                    self.assertFalse(any(plane))
                    continue
                self.assertTrue(any(plane))
                for i, sample in enumerate(plane):
                    gain = max(0, min(1, (i-55)/74, (1345-i)/1002))
                    self.assertAlmostEqual(sample, gain*block.pcm[i*block.channels+routes[ch]], delta=2e-8)

    def reject(self, mode, unit, status, **options):
        with self.assertRaises(ooa.Error) as error:
            decode(mode, unit, **options)
        self.assertEqual((error.exception.status_name, error.exception.diagnostic['stage']), (status, 'oamd'))

    def test_group_boundaries_even_with_explicit_timings(self):
        d, u = CORE + properties(DOWN), FULL + properties(UP)
        common_only = group([(0, 1)], common=True)
        good = packet(0, u, dmx=d, oamd=common_only)
        # Additional data bytes are bounded inside the OAMD substream.
        extra = bits([(1, 1), (1, 1), (0, 1), (1, 1), (0, 1), (0, 8), (0, 1)])
        for mode in ('adaptive_core', 'adaptive'):
            self.check_pcm(mode, good, packet(0, u, dmx=d))
            for invalid in (group(GROUP)[:-1], group(GROUP) + b'\0', group(timing(0)),
                            group(timing(0, (3, 0), (3, 1))), extra[:-1]):
                with self.subTest(mode=mode, oamd=invalid):
                    self.reject(mode, packet(0, u, dmx=d, oamd=invalid), 'corrupt')
            self.reject(mode, packet(0, u, dmx=d, oamd=group(GROUP), oamd_independent=False), 'corrupt')
            self.check_pcm(mode, packet(0, u, dmx=d, oamd=extra), good)
            self.reject(mode, packet(0, u, dmx=DMX_GROUP + properties(DOWN), oamd=common_only), 'unsupported')

    def test_empty_common_table(self):
        # §6.2.8.1. Each source declares the distribution bit before the
        # table. OAMD follows it with the timing, TOC with the upmix count.
        if not library.capabilities().get('ac4_distributed_beds'):
            self.skipTest('requires distributed beds')
        from fixtures.ac4_adaptive import assigned_packet
        from fixtures.ac4_hfr import fragment

        def parts(table):
            common = [(1, 1), (1, 1), (table is not None, 1)]
            if table is not None:
                common += [(0, 1), (table, 8)]
            unit = assigned_packet(2, False, 0, bed_code(0), 2, index=3, common=common)
            return fragment(unit, 11, 4, 0, dmx_assignment_bits=6, common_bits=sum(w for _, w in common))

        options = dict(bind_slots=True, allow_distributed_beds=True, hfr=True)
        for mode in ('adaptive_core', 'adaptive'):
            plain, = decode(mode, *parts(None), **options)
            empty, = decode(mode, *(parts(x)[i] for i, x in enumerate((None, 0, 0x40, None))), **options)
            self.assertEqual((empty.pcm, empty.slots, empty.object_updates),
                             (plain.pcm, plain.slots, plain.object_updates))
            self.assertEqual(empty.distribute_bed_channels, mode == 'adaptive_core')
            self.reject(mode, parts(None)[0] + parts(0x30)[1], 'unsupported', **options)  # Reserved headphone mode.

    def test_warp_sources_and_fragment_assembly(self):
        from fixtures.ac4_hfr import fragment

        # Tables 7 and 113–114. The TOC may send trim without timing,
        # and the separate OAMD may send timing without trim.
        off, warp, near = 0x82, 0xa2, 0x26

        def unit(toc, table, *, down_y=12, up_y=9):
            header = [(0, 1)] if table is None else [(0b11010, 5), (table, 8)]
            down = DMX_GROUP + [(2, 3)] + point(0, down_y, 0) + point(62, 0, 0)
            up = UMX_DMX + [(2, 3)] + [field for x in UP for field in point(x, up_y, 0)]
            return packet(0, up, dmx=down, lfe=True, index=3, oamd=bits(header + CORE), toc_table=toc)

        def split(toc, table):
            return fragment(unit(toc, table), 11, 4, 0, common_bits=12)

        for mode, y in (('adaptive_core', 12), ('adaptive', 9)):
            plain, = decode(mode, unit(None, None))
            expected, = decode(mode, unit(None, None, down_y=24, up_y=18))
            self.assertEqual(plain.object_updates[1].y, y/62)
            self.assertEqual(expected.object_updates[1].y, 2*y/62)
            # The only warp arrives in the second TOC. Neither the next
            # headphone mode nor the last empty declaration cancels it.
            parts = [split(t, None)[i] for i, t in enumerate((None, warp, near, None))]
            for data in ([unit(warp, None)], [unit(near, warp)], [unit(warp, warp)], parts, split(None, warp)):
                actual, = decode(mode, *data, hfr=True)
                self.assertEqual(actual.pcm, plain.pcm)
                self.assertEqual(actual.object_updates, expected.object_updates)
            self.reject(mode, unit(warp, off), 'unsupported')
            self.reject(mode, split(warp, None)[0] + split(off, None)[1], 'corrupt', hfr=True)
        # Full uses the Core signals before rendering. An out-of-room
        # position in the unrendered portion leaves the matrix intact.
        outside = unit(warp, None, down_y=32)
        self.reject('adaptive_core', outside, 'unsupported')
        self.assertEqual(decode('adaptive', outside)[0].pcm, decode('adaptive', unit(warp, None))[0].pcm)

    def test_trim_declared_in_toc_or_group(self):
        from fixtures.ac4_adaptive import common_trim, packet as adaptive
        from fixtures.ac4_hfr import fragment

        # Core and Full use different positions and the same LFE. Full's
        # second point opts out without changing the first point's gain.
        d = timing(7, (1, 0)) + [(2, 3)] + point(0, 31, 0)
        u = UMX_DMX + [(2, 3)] + point(0, 0, -15) + point(62, 31, 15)[:-1] + [(1, 1), (0, 4), (0x80, 8)]

        def parts(height):
            common = common_trim(surround=8, height=height)
            packet = adaptive(1, True, 0, index=3, wet=True, common=common, dmx=d, umx=u)
            return fragment(packet, 11, 4, 0, common_bits=sum(w for _, w in common))

        for mode, levels in (('adaptive_core', (0, -6)), ('adaptive', (0, -15, 0))):
            baseline, = decode(mode, adaptive(1, True, 0, index=3, wet=True, dmx=d, umx=u))
            block, = decode(mode, *parts(14), hfr=True)
            self.assertEqual(block.pcm, baseline.pcm)
            self.assertEqual(len(block.object_updates), len(levels))
            for update, db in zip(block.object_updates, levels):
                self.assertAlmostEqual(update.gain, 10**(db/20), delta=1e-15)
            self.reject(mode, parts(14)[0] + parts(15)[1], 'corrupt', hfr=True)

        # The independent group can supply the same controls instead
        # of the TOC. Opposite explicit warp declarations conflict.
        header = [(1, 1)] + common_trim(surround=8, height=14)
        data = bits(header + CORE)
        fields = UMX_GROUP + point(0, 31, 15)*3
        full, = decode('objects', packet(0, fields, oamd=data))
        self.assertAlmostEqual(full.object_updates[0].gain, 10**(-21/20), delta=1e-15)
        self.reject('objects', packet(0, fields, oamd=data, toc_table=0xa2), 'unsupported')

    def test_layout_trim_on_fragmented_core_and_full(self):
        from fixtures.ac4_adaptive import layout_trim, packet as adaptive
        from fixtures.ac4_hfr import fragment

        d = timing(0, (0, 0)) + [(2, 3)] + point(0, 31, 0)
        u = UMX_DMX + [(2, 3)] + point(0, 0, 15) + point(62, 31, 0)[:-1] + [(1, 1), (0, 4), (0x80, 8)]
        # The separate LFE and the second Full point are exempt. Only
        # the third transmission carries a table, shared by both modes.
        def parts(common):
            coded = adaptive(1, True, 0, index=3, wet=True, common=common, dmx=d, umx=u)
            return fragment(coded, 11, 4, 0, common_bits=sum(w for _, w in common))

        rows = ['default', 'off'] + [(None, 8, 14)]*7
        controls = layout_trim(rows, warp=True)
        packets = list(parts([(4, 3)]))
        packets[2] = parts(controls)[2]
        for layout, core_db, full_db in (('2.0', -4.5, -4.5), ('5.1', 0, 0), ('5.1.4', -6, -15)):
            for mode, db in (('adaptive_core', core_db), ('adaptive', full_db)):
                with self.subTest(layout=layout, mode=mode):
                    block, = decode(mode, *packets, hfr=True, trim_layout=layout)
                    self.assertEqual((block.frames, block.rate_fraction, block.object_updates[0].gain), (1601, 4, 1))
                    self.assertAlmostEqual(block.object_updates[1].gain, 10**(db/20), delta=1e-15)
                    if mode == 'adaptive':
                        self.assertEqual((block.object_updates[2].gain, block.object_updates[2].y), (1, 1))

        # An explicit disagreement in row 8 is still ambiguous for
        # stereo, even when the selected row is identical.
        packets[3] = parts(layout_trim(rows[:-1] + ['default'], warp=True))[3]
        self.reject('adaptive', b''.join(packets), 'corrupt', hfr=True, trim_layout='2.0')
        nonuniform = layout_trim(['off']*8 + ['default'])
        other = packet(0, UMX_GROUP + properties(UP), oamd=bits([(1, 1)] + nonuniform + CORE), toc_table=0x82)
        self.reject('objects', other, 'unsupported', trim_layout='2.0')

    def test_core_bed_distribution_in_group(self):
        if not library.capabilities().get('ac4_ajoc_slots'):
            self.skipTest('requires adaptive Core assignments')
        # The common flag is in a separate OAMD substream. Both bed
        # signals inherit its timing, Full uses a dynamic-only assignment.
        def source(distribute):
            common = [(1, 1), (1, 1), (distribute, 1), (0, 1)]
            return packet(0, UMX_DMX + properties(UP), dmx=DMX_GROUP + [(2, 3)]*2,
                          dmx_assignment=bed_code(0), oamd=bits(common + CORE))

        plain, distributed = source(False), source(True)
        with library.ac4_reader(ajoc='adaptive_core', bind_slots=True) as reader:
            with self.assertRaises(ooa.Error) as failure:
                reader.push(distributed)
            self.assertEqual((failure.exception.status_name, failure.exception.diagnostic['stage']),
                             ('unsupported', 'oamd'))
            reader.reset()
            block, = reader.decode([plain])
            self.assertEqual([s.bed_role for s in block.slots], [0, 1])
            self.assertEqual([u.sample_offset for u in block.object_updates], [49, 49])
        self.assertEqual(decode('adaptive', plain)[0].pcm, decode('adaptive', distributed)[0].pcm)
        if library.capabilities().get('ac4_distributed_beds'):
            bed, = decode('adaptive_core', distributed, bind_slots=True, allow_distributed_beds=True)
            self.assertTrue(bed.distribute_bed_channels)
            self.assertEqual((bed.slots, bed.object_updates, bed.pcm), (block.slots, block.object_updates, block.pcm))
            self.assertTrue(all(any(bed.pcm[ch::2]) for ch in range(2)))

            # Without opt-in, the unsupported flag precedes the truncated
            # group timing. A reader accepting the flag must parse the rest.
            short = packet(0, UMX_DMX + properties(UP), dmx=DMX_GROUP + [(2, 3)]*2,
                           dmx_assignment=bed_code(0), oamd=b'\xe8')
            for allow, status in ((False, 'unsupported'), (True, 'corrupt')):
                with self.assertRaises(ooa.Error) as failure:
                    decode('adaptive_core', short, bind_slots=True, allow_distributed_beds=allow)
                self.assertEqual((failure.exception.status_name, failure.exception.diagnostic['stage']),
                                 (status, 'oamd'))

    def test_full_bed_distribution_sources(self):
        caps = library.capabilities()
        if not (caps.get('ac4_ajoc_slots') and caps.get('ac4_distributed_beds')):
            self.skipTest('requires A-JOC bed distribution')

        # Table 7. Core has a dedicated LFE and two points. Full has the
        # same LFE, L/R bed and a point. Both inherit the group schedule.
        def source(toc, external):
            header = [(0, 1)] if external is None else [(1, 1), (1, 1), (external, 1), (0, 1)]
            return packet(0, UMX_DMX + [(2, 3)]*3 + position(42), dmx=DMX_GROUP + properties(DOWN, True),
                          lfe=True, assignment=bed_code(0), oamd=bits(header + CORE), toc_distribute=toc)

        options = dict(bind_slots=True, allow_distributed_beds=True)
        plain, = decode('adaptive', source(None, None), **options)
        self.assertEqual([s.kind for s in plain.slots], [2, 2, 2, 4])
        self.assertEqual([(u.signal_index, u.sample_offset) for u in plain.object_updates], [(i, 49) for i in range(4)])
        for toc in (None, False, True):
            for external in (None, False, True):
                with self.subTest(toc=toc, external=external):
                    unit = source(toc, external)
                    core, = decode('adaptive_core', unit, **options)
                    self.assertFalse(core.distribute_bed_channels)
                    self.check_updates(core, DOWN, CORE_TIMES, True)
                    if toc is not None and external is not None and toc != external:
                        self.reject('adaptive', unit, 'unsupported', **options)
                    else:
                        full, = decode('adaptive', unit, **options)
                        self.assertIs(full.distribute_bed_channels, bool(toc or external))
                        self.assertEqual((full.slots, full.object_updates, full.pcm),
                                         (plain.slots, plain.object_updates, plain.pcm))

    def test_group_trim_from_another_ajoc_descriptor(self):
        from fixtures.ac4_adaptive import common_trim, group_fragments, packet as adaptive

        # §6.3.9.2.1. The last TOC entry can supply the trim for the
        # first. Each lane retains its own individual timing and ramp.
        def parts(left, right):
            units, widths = [], []
            for height, schedule in zip((left, right), (CORE, FULL)):
                common = None if height is None else common_trim(height=height, warp=True)
                widths.append(sum(n for _, n in (common or [])))
                units.append(adaptive(2, False, 0, index=3, common=common, wet=True,
                                      dmx=schedule + point(0, 9, 15)*2,
                                      umx=UMX_DMX + point(62, 9, 15)*3))
            return group_fragments(0, units, index=11, fraction=4, common_bits=widths)

        absent = parts(None, None)
        head = parts(8, None)
        tail = parts(None, 8)
        for mode, n in (('adaptive_core', 2), ('adaptive', 3)):
            original, = decode(mode, *absent, hfr=True)
            repeated, = decode(mode, *parts(8, 8), hfr=True)
            self.assertEqual(repeated.pcm, original.pcm)
            self.assertTrue(all(u.gain == 1 for u in original.object_updates))
            self.assertEqual([(u.sample_offset, u.ramp_samples) for u in repeated.object_updates],
                             CORE_TIMES*n + FULL_TIMES*n)
            for u in repeated.object_updates:
                self.assertEqual(u.y, 18/62)
                self.assertAlmostEqual(u.gain, 10**(-6/20))
            for source in (head, tail, (absent[0], tail[1], absent[2], head[3])):
                actual, = decode(mode, *source, hfr=True)
                self.assertEqual((actual.object_updates, actual.pcm), (repeated.object_updates, original.pcm))
            self.reject(mode, b''.join(parts(8, 14)), 'unsupported', hfr=True)
            self.reject(mode, head[0] + parts(None, 14)[1], 'corrupt', hfr=True)

    def test_group_distribution_from_a_point_substream(self):
        from fixtures.ac4_adaptive import assigned_full, group_fragments, packet as adaptive

        def parts(left, right, *, both_beds=False):
            units, assignments = [], []
            for i, flag in enumerate((left, right)):
                common = None if flag is None else [(1, 1), (flag, 1), (0, 1)]
                if i or both_beds:
                    units.append(assigned_full(4, False, 0, bed_code(0), 2, index=3, common=common))
                    assignments.append((1, 6))
                else:
                    units.append(adaptive(3, False, 0, index=3, common=common))
                    assignments.append((1, 1))
            return group_fragments(0, units, index=11, fraction=4, assignments=assignments)

        options = dict(hfr=True, bind_slots=True, allow_distributed_beds=True)
        empty = parts(None, None)
        marked = [empty[0], parts(1, None)[1], *empty[2:]]
        self.reject('adaptive', b''.join(marked), 'unsupported', hfr=True, bind_slots=True)
        # The second substream alone has a bed, and only in the upmix.
        core, = decode('adaptive_core', *marked, hfr=True)
        self.assertFalse(core.distribute_bed_channels)
        full, = decode('adaptive', *marked, **options)
        plain, = decode('adaptive', *empty, **options)
        self.assertTrue(full.distribute_bed_channels)
        self.assertFalse(plain.distribute_bed_channels)
        self.assertEqual((full.slots, full.object_updates, full.pcm), (plain.slots, plain.object_updates, plain.pcm))
        if library.feature_support('oamd_render'):
            from ooa.ac4_scene import render_objects
            # The second bed signal is R, at frame offset 53. Its
            # 1,536-sample ramp feeds a calibrated auxiliary speaker.
            params = dict(layout='5.1.4', bed_arrays={'front_right': (.6, .8)})
            enabled, = render_objects(library, [full], **params)
            disabled, = render_objects(library, [plain], **params)
            self.assertFalse(any(disabled.planes[-1]))
            self.assertTrue(any(enabled.planes[-1]))
            for i, x in enumerate(full.pcm[5::8]):
                gain = min(1, max(0, (i-52)/1537))
                self.assertAlmostEqual(enabled.planes[-1][i], x*gain*.8, delta=2e-8)
        for flags in ((None, 1), (1, None)):
            bed, = decode('adaptive', *parts(*flags, both_beds=True), **options)
            self.assertTrue(bed.distribute_bed_channels)
        self.reject('adaptive', b''.join(parts(1, 0)), 'unsupported', **options)
        self.reject('adaptive', marked[0] + marked[1] + parts(None, 0)[2], 'corrupt', **options)

    def test_fragmented_bed_declarations(self):
        caps = library.capabilities()
        if not (caps.get('ac4_ajoc_slots') and caps.get('ac4_hfr')):
            self.skipTest('requires adaptive Core assignments and HFR')
        from fixtures.ac4_hfr import RATES, fragment

        # One coded AU. The separate OAMD can be cut independently
        # of the audio, and common data can occur in any TOC.
        def source(tocs, external=None):
            header = [(0, 1)] if external is None else [(1, 1), (1, 1), (external, 1), (0, 1)]
            count = len(tocs)
            parts = []
            for i, toc in enumerate(tocs):
                unit = packet(0, UMX_DMX + properties(UP), dmx=DMX_GROUP + [(2, 3)]*2,
                              dmx_assignment=bed_code(0), oamd=bits(header + CORE),
                              index=RATES[11, count], toc_distribute=toc)
                parts.append(fragment(unit, 11, count, 0, dmx_assignment_bits=6)[i])
            return b''.join(parts)

        options = dict(bind_slots=True, hfr=True)
        plain, = decode('adaptive_core', source([None, None], False), **options)
        for flags in ([None, False], [False, None]):
            block, = decode('adaptive_core', source(flags, False), **options)
            self.assertEqual((block.pcm, block.slots, block.object_updates),
                             (plain.pcm, plain.slots, plain.object_updates))
        if not caps.get('ac4_distributed_beds'):
            return

        marked = source([None, True, None, None])
        self.reject('adaptive_core', marked, 'unsupported', **options)
        options['allow_distributed_beds'] = True
        # A missing declaration leaves the last explicit value intact.
        ref, = decode('adaptive_core', source([None]*4, True), **options)
        self.assertTrue(ref.distribute_bed_channels and any(ref.pcm))
        for data in (marked, source([True, None, True, None], True)):
            block, = decode('adaptive_core', data, **options)
            self.assertTrue(block.distribute_bed_channels)
            self.assertEqual((block.pcm, block.slots, block.object_updates), (ref.pcm, ref.slots, ref.object_updates))
        for flag in (False, True):
            self.reject('adaptive_core', source([None, flag, None, None], not flag), 'unsupported', **options)
            conflict = source([None, flag, None, not flag])
            self.reject('adaptive_core', conflict, 'corrupt', **options)
            # Full has only points. The Core bed does not change its binding.
            full, = decode('adaptive', conflict, **options)
            self.assertFalse(full.distribute_bed_channels)
            self.check_updates(full, UP, CORE_TIMES)

    def test_bed_flags_follow_presentation_across_fragments(self):
        if not library.capabilities().get('ac4_distributed_beds'):
            self.skipTest('requires distributed beds')
        from fixtures.ac4_hfr import RATES, _source
        from fixtures.ac4_presentations import multiplex

        # Two IDs share audio but declare different flags. Swap their
        # directory indices between the two halves of a single audio AU.
        def part(flag, phase):
            rate = RATES[11, 2]
            unit = packet(0, UMX_DMX + properties(UP), dmx=DMX_GROUP + [(2, 3)]*2,
                          dmx_assignment=bed_code(0), oamd=bits([(0, 1)] + CORE),
                          index=rate, toc_distribute=flag)
            sync, compat, pres, oamd, desc, audio, (p, m, a) = _source(unit, rate, dmx_assignment_bits=6)
            if phase:
                return 0, compat, 0, 0, desc, 0, (b'', m[1:], a[1:])
            return sync, compat, pres, oamd, desc, audio, (p, m[:1], a[:1])

        units = [multiplex(i, 11, (part(True, i), part(False, i)), order=(i, 1-i),
                           fractions=(2, 2), shared_audio=True) for i in range(2)]
        options = dict(bind_slots=True, hfr=True, allow_distributed_beds=True)
        for identifier in (0, 7):
            block, = decode('adaptive_core', *units, presentation_id=identifier, **options)
            self.assertEqual(block.distribute_bed_channels, identifier == 0)
        for index in (0, 1):
            with self.assertRaises(ooa.Error) as caught:
                decode('adaptive_core', *units, presentation_index=index, **options)
            self.assertEqual((caught.exception.status_name, caught.exception.diagnostic['stage']),
                             ('unsupported', 'base'))

    def test_full_without_source(self):
        # Static Core has no DMX schedule. Adaptive Core can finish
        # without decoding the Full metadata after the matrix.
        fields = properties(UP, twice=True)
        unit = packet(0, UMX_DMX + fields, oamd=group(GROUP))
        self.reject('objects', unit, 'corrupt')
        self.assertEqual(decode('core', unit)[0].pcm, decode('core', packet(0, GROUP + fields))[0].pcm)
        d = CORE + properties(DOWN)
        missing = packet(0, UMX_GROUP + properties(UP), dmx=d, oamd=group([(0, 1)]))
        self.reject('adaptive', missing, 'unsupported')
        self.check_pcm('adaptive_core', missing, packet(0, FULL + properties(UP), dmx=d))

    def test_pending_error_and_reset(self):
        first = packet(0, UMX_GROUP + properties(UP), oamd=group(FULL), index=11)
        reuse = UMX_GROUP + [(6, 4)]*3
        valid = packet(1, reuse, oamd=group(timing(15, (12, 0))), index=11)
        with library.ac4_reader(ajoc='objects', input_mode='access_unit') as reader:
            # Removing the group also moves the dependent audio from slot
            # 2 to 1. Start in slot 1 to test missing timing in isolation.
            inline = packet(0, FULL + properties(UP), index=11)
            for initial, oamd, status, stage in (
                    (inline, None, 'unsupported', 'oamd'),
                    (first, None, 'unsupported', 'base'),
                    (first, group([(0, 1)]), 'unsupported', 'oamd'),
                    (first, group(timing(16, (12, 0))), 'corrupt', 'oamd')):
                reader.reset()
                self.assertEqual(reader.push(initial[4:]), (len(initial)-4, None))
                invalid = packet(1, reuse, oamd=oamd, index=11)
                with self.assertRaises(ooa.Error) as error:
                    reader.push(invalid[4:])
                diag = error.exception.diagnostic
                self.assertEqual((error.exception.status_name, diag['stage'], diag['access_unit'], diag['byte']),
                                 (status, stage, 1, len(initial)-4))
                with self.assertRaises(ooa.Error) as retry:
                    reader.finish()
                self.assertEqual(retry.exception.diagnostic, diag)
            reader.reset()
            head, tail = reader.decode([first[4:], valid[4:]])
        self.check_updates(head, UP, FULL_TIMES)
        self.check_updates(tail, UP, [(399, 0)])


if __name__ == '__main__':
    from python_wrapper_tests import preload_sanitizer
    preload_sanitizer(sys.argv[1])
    sys.path.insert(0, sys.argv[2])
    import ooa
    library = ooa.Library(sys.argv[1])
    GroupTiming.tool = sys.argv[3:]
    unittest.main(argv=sys.argv[:1])
