# SPDX-License-Identifier: Apache-2.0
"""MPEG-H fixed and reassigned ambience from FD spectra to ACN/N3D and speaker PCM."""
from array import array
from dataclasses import replace
import math
from pathlib import Path
import sys
import unittest

from adm_hoa import DECODE
from coded_mp4_fixture import box, movie
from fixtures import mpegh_bed as bed, mpegh_hoa as hoa, mpegh_oam as oam
from fixtures import mpegh_hoa_higher as higher, mpegh_mixed as mixed
from fixtures.mpegh_fd import N, align, bits
from fixtures.mpegh_hoa_dynamic import EMPTY, HOLD, RELEASE, VariableField, ambient, direction
from mpegh_bed import mhas
from mpegh_fd_cli import MOVIE, TRACK, roll_extension
from mpegh_lengths import element
from mpegh_mp4 import SYNC, TRIM, packet
from mpegh_oam import ObjectFile


PROFILE = 'mpegh-hoa'
MIXED = 'mpegh-bed-hoa'
OBJECTS = 'mpegh-oam-hoa'
FIRST = hoa.metadata(hoa.START, *hoa.FIRST)
DELTA = hoa.metadata(None, *hoa.SECOND)


def raw(config):
    return library.mpegh_reader(hoa=True, input_mode='access_unit', raw_config=config)


def require_mixed():
    if library.abi < (1, 131) or not hasattr(library, 'can_decode_mpegh_bed_hoa'):
        raise unittest.SkipTest('mixed sound fields require ABI 1.131')


def require_object_hoa():
    if library.abi < (1, 132) or not hasattr(library, 'can_decode_mpegh_object_hoa'):
        raise unittest.SkipTest('objects with a sound field require ABI 1.132')


def mixed_config(cicp, order, preroll, early, *, delay=False):
    if order == 1:
        return hoa.config(beds=(cicp,), level=13, preroll=preroll, early=early, lengths=True, delay=delay)
    return higher.config(order, level=14, beds=(cicp,), preroll=preroll, delay=delay)


def mixed_fixed(cicp, order, *, preroll=False, early=False):
    """Independent bed and field spectra sharing the same AU and pre-roll."""
    def channels(sequence, frequencies, i):
        source = iter(frequencies)
        for kind in sequence:
            bins = tuple(next(source) for _ in range(2 if kind == 'P' else 1))
            yield element(bed.audio_bits(cicp, i, sequence=kind, frequencies=bins))

    config = mixed_config(cicp, order, preroll, early)
    if order == 1:
        def unit(i, prefix):
            bed_bits = ''.join(channels(oam.bed_elements(cicp), bed.bins(cicp), i))
            audio = ''.join(channels('PSS', (4, 5, 6, 7), i))
            metadata = oam.extension((FIRST, DELTA)[i])
            group = metadata + bed_bits if early else bed_bits + metadata
            return align(str(1-i) + prefix + group + audio)

        field = hoa.reference(preroll=preroll)
    else:
        start, first, second = higher.gains(order)
        metadata = higher.metadata(order, start, first), higher.metadata(order, None, second)

        def unit(i, prefix):
            return higher.au(order, i, metadata[i], prefix + bed.audio_bits(cicp, i, sequence=oam.bed_elements(cicp)))

        field = higher.reference(order, preroll=preroll)
    roll = oam.roll(unit(0, '0')) if preroll else ''
    frames = unit(0, roll), unit(1, '0' if preroll else '')
    return config, frames, bed.reference(cicp, preroll=preroll), field


def mixed_vectors(order):
    """Two background CPE signals and a single foreground vector transport."""
    from fixtures.mpegh_fd import reference
    from fixtures.mpegh_history import BOUNDARIES, HISTORY
    from fixtures.mpegh_hoa_vectors import REUSE, SCALAR, VectorField
    field = VectorField(order, -1, 1, time=7, cosine=True)
    config = hoa.config(hoa=field.descriptor(), sequence=field.sequence, beds=(2,), reference=2,
                        level=11 if order == 2 else 12, fragmented=True)
    words = bytes((41*k+27) % 256 for k in range((order+1)**2))
    first = field.metadata(True, (SCALAR,), words)
    change = field.metadata(False, (REUSE,), words[::-1])
    units = []
    for i, (payload, segment) in enumerate(((first, '11'), (change[:2], '10'), (change[2:], '01'))):
        pair = bits(bytes.fromhex(HISTORY[i][0]))[1:BOUNDARIES[i][2]]
        units.append(field.unit(i == 0, payload, prefix=pair, segment=segment))
    speakers = reference([spectrum for _, spectrum in HISTORY[:3]])
    coefficients = field.interpolated([(field.column(v),) for v in (words, words, words[::-1])])
    return config, units, speakers, coefficients


def trimmed(head, tail, config=hoa.config(), frames=hoa.frames()):
    first, second = frames
    return (SYNC + packet(1, config) + packet(17, (0xa000 + head).to_bytes(2, 'big'))
            + packet(2, first) + packet(17, (0x8000 + tail).to_bytes(2, 'big')) + packet(2, second))


def check_repeated_edits(case, codec, data, boxes, expected):
    bare = codec == b'mha1'
    for start in (None, 2**45 + 7):
        with case.subTest(codec=codec, start=start):
            # Cross the third AU boundary, insert silence and repeat the same excerpt.
            cut = (116, (start or 0) + (1 if bare else 2)*1920 - 60)
            track, _ = movie(data, [1920]*len(data), codec, boxes, scale=90000, movie_scale=48000,
                             sync=[True]+[False]*(len(data)-1), start=start, edit_version=1,
                             edits=[cut, (7, -1), cut])
            report, pcm = case.decode(track, *MOVIE, profile=PROFILE)
            case.assertEqual((report['frames'], report['embedded_preroll_units']), (239, int(bare)))
            part = expected[2*N-32:2*N+84]
            bed.compare('HOA', pcm, part+[(0.,)*16]*7+part, speakers=range(16))


def require_higher():
    if not library.capabilities().get('mpegh_fd_hoa_higher'):
        raise unittest.SkipTest('requires higher-order MPEG-H FD')


def require_variable_completion():
    if library.abi < (1, 128) or not hasattr(ooa, 'MPEGH_FD_METADATA_AT_END'):
        raise unittest.SkipTest('variable HOA completion timing requires ABI 1.128')


def variable_ambience(order):
    field = VariableField(order, 0, 3)
    last = '10' if order == 2 else '111'
    zero = '0' * len(last)
    frames = (field.frame(True, (ambient(last, 0), EMPTY)),
              field.frame(False, (RELEASE, ambient(zero))),
              field.frame(False, (ambient(zero[:-1] + '1'), HOLD)))
    acn = order**2 - 1
    return field, field.config(diff=order-1), frames, field.expected([(acn, None), (acn, 1), (2, 1)])


def ear_projection(name, order):
    # Reuse the Python EAR AllRAD fixture from the renderer tests. Limit
    # the SN3D columns to the input order, convert to N3D and restore power.
    data = (Path(__file__).parent / 'fixtures/ear_hoa_reference.hpp').read_text(encoding='utf-8')
    table = data.split(f' {name}_weighted[', 1)[1].split('};', 1)[0]
    rows = [line.strip(' {},').split(',')[:(order+1)**2] for line in table.splitlines()[1:]]
    n3d = [[float(x)/math.sqrt(2*math.isqrt(i)+1) for i, x in enumerate(row)] for row in rows]
    power = sum(x*x for row in n3d for x in row)
    return [[x/math.sqrt(power) for x in row] for row in n3d]


class HoaHost(unittest.TestCase):
    def check_block(self, block, expected, order=1):
        count = (order+1)**2
        self.assertEqual((block.hoa_order, block.hoa_normalization), (order, 'n3d'))
        self.assertEqual((block.bed_channels, block.speakers, block.cicp_layout, block.cicp_speakers), (0, (), 0, ()))
        self.assertEqual((block.object_count, block.object_updates, block.uniform_spread), (0, (), None))
        self.assertEqual((block.sample_rate, block.channels, block.frames), (48000, count, len(expected)))
        self.assertEqual(len(block.pcm), count * block.frames)
        for n, row in enumerate(expected):
            for acn, value in enumerate(row):
                self.assertAlmostEqual(block.pcm[count*n + acn], value, delta=1e-7 if order == 1 else 1e-6,
                                       msg=f'AU {block.access_unit}, ACN {acn}, sample {n}')

    def test_opt_in(self):
        self.assertTrue(library.capabilities()['mpegh_fd_hoa'])
        with self.assertRaises(TypeError):
            library.mpegh_reader(hoa=1)
        for options in (dict(bed=True, downmix_layout=2), dict(objects=True, bed=True),
                        dict(spread=True), dict(mae=True, positions=True)):
            with self.assertRaises(ValueError):
                library.mpegh_reader(hoa=True, **options)
        for options in ({}, dict(bed=True), dict(objects=True), dict(objects=True, spread=True)):
            with self.assertRaises(ooa.Error) as error:
                library.mpegh_reader(input_mode='access_unit', raw_config=hoa.config(), **options)
            self.assertEqual(error.exception.status_name, 'unsupported')

    def test_bed_hoa_boundaries(self):
        require_mixed()
        config = hoa.config(beds=(2,))
        with self.assertRaises(ooa.Error) as error:
            raw(hoa.config(delay=True))
        self.assertEqual(error.exception.status_name, 'unsupported')
        for options in (dict(bed=True), dict(hoa=True), dict(objects=True)):
            with self.assertRaises(ooa.Error) as error:
                library.mpegh_reader(input_mode='access_unit', raw_config=config, **options)
            self.assertEqual(error.exception.status_name, 'unsupported')
        # Mixed mode requires a channel prefix and a single, final HOA
        # group. The full transport count contributes to the LC level.
        for invalid in (hoa.config(), bed.config(6), oam.config(True), hoa.config(beds=(2,), last=True),
                        hoa.config(beds=(2,), level=11, reference=2), hoa.config(beds=(2,), level=0x11),
                        hoa.config(beds=(2,), sequence='SS')):
            with self.subTest(config=invalid.hex()), self.assertRaises(ooa.Error) as error:
                library.mpegh_reader(input_mode='access_unit', raw_config=invalid, bed=True, hoa=True)
            self.assertEqual(error.exception.status_name, 'unsupported')

    def test_bed_hoa_fixed(self):
        require_mixed()
        # HOA metadata can precede the bed or sit at its boundary. The
        # 12+16 case fills all 28 LC4 slots and escapes the element count.
        for cicp, order, early in ((6, 1, True), (6, 1, False), (16, 2, False), (19, 3, False)):
            cfg, units, speakers, field = mixed_fixed(cicp, order, preroll=True, early=early)
            expected = [a+b for a, b in zip(speakers, field)]
            with self.subTest(cicp=cicp, order=order, early=early), \
                    library.mpegh_reader(hoa=True, bed=True, input_mode='access_unit', raw_config=cfg) as reader:
                a, b = reader.decode(units)
                self.assertEqual((a.preroll_count, b.start_sample, b.bed_channels), (1, N, len(speakers[0])))
                self.assertEqual((b.cicp_layout, b.speakers, b.hoa_order), (cicp, bed.LAYOUTS[cicp], order))
                bed.compare('bed+HOA', (a.pcm+b.pcm).tobytes(), expected, speakers=range(b.channels))
                reader.reset(epoch=0)
                self.assertEqual(list(reader.decode(units, preroll=1)), [b])

            # The receiver flag applies to format conversion. The mixed
            # source slots and trim clock match the uncompensated raw input.
            if library.abi >= (1, 133):
                cfg = mixed_config(cicp, order, True, early, delay=True)
            data = trimmed(219, 37, cfg, units)
            with library.mpegh_reader(hoa=True, bed=True) as reader:
                head, tail = reader.decode(data[i:i+1] for i in range(len(data)))
                self.assertEqual(head.pcm + tail.pcm, (a.pcm+b.pcm)[219*a.channels:-37*a.channels])
            if not library.capabilities()['scene_render']:
                continue
            from mpegh_oam_render import LAYOUTS
            layout, slots = next((name, slots) for code, name, slots in LAYOUTS if code == cicp)
            matrix = ear_projection({6: 'five_one', 16: 'five_one_four', 19: 'seven_one_four'}[cicp], order)
            with library.renderer(layout, sample_rate=48000) as renderer:
                for block in (head, tail):
                    out = renderer.process(block.scene())
                    self.assertEqual((out.start_sample, out.delay_samples), (block.start_sample, 0))
                    for ch, slot in enumerate(slots):
                        for i, sample in enumerate(out.planes[ch], start=219 + block.start_sample):
                            value = speakers[i][slot] + sum(g*x for g, x in zip(matrix[ch], field[i]))
                            self.assertAlmostEqual(sample, value, delta=1e-6)

    def test_bed_hoa_distinct_groups(self):
        require_mixed()
        cfg = hoa.config(beds=(2, 2), reference=2)
        with self.assertRaises(ooa.Error) as error:
            library.mpegh_reader(bed=True, hoa=True, input_mode='access_unit', raw_config=cfg)
        self.assertEqual(error.exception.status_name, 'unsupported')
        units = [hoa.au(i, md, prefix=bed.audio_bits(2, i, sequence='PP', frequencies=(8, 9, 10, 11)))
                 for i, md in enumerate((FIRST, DELTA))]
        with library.mpegh_reader(bed=True, hoa=True, separate_beds=True) as reader:
            a, b = reader.decode([mhas(cfg, *units)])
        self.assertEqual((b.cicp_layout, b.bed_group_starts, b.speakers), (0, (0, 2), ('L', 'R')*2))
        expected = [s[4:]+h for s, h in zip(bed.reference(12), hoa.reference())]
        bed.compare('two beds+HOA', (a.pcm+b.pcm).tobytes(), expected, speakers=range(8))
        frame = b.scene()
        first, second, field = frame.elements
        self.assertEqual(len(set(frame.signal_ids)), 8)
        self.assertEqual(first.signal_ids + second.signal_ids + field.signal_ids, frame.signal_ids)
        self.assertEqual([c.acn for c in field.hoa_components], list(range(4)))
        if library.capabilities()['scene_render']:
            matrix = ear_projection('stereo', 1)
            with library.renderer('2.0', sample_rate=48000) as renderer:
                for block in (a, b):
                    for ch, plane in enumerate(renderer.process(block.scene()).planes):
                        for i, sample in enumerate(plane, start=block.start_sample):
                            row = expected[i]
                            value = row[ch] + row[ch+2] + sum(g*x for g, x in zip(matrix[ch], row[4:]))
                            self.assertAlmostEqual(sample, value, delta=1e-6)

    def test_bed_hoa_transport_expansion(self):
        require_mixed()
        for order in (2, 3):
            config, units, speakers, coefficients = mixed_vectors(order)
            expected = [s+h for s, h in zip(speakers, coefficients)]
            with self.subTest(order=order), library.mpegh_reader(
                    bed=True, hoa=True, input_mode='access_unit', raw_config=config, metadata_at_end=True) as reader:
                a, b, c = reader.decode(units)
                self.assertEqual((a.bed_channels, a.channels, a.hoa_order), (2, len(expected[0]), order))
                bed.compare('bed+vector', (a.pcm+b.pcm+c.pcm).tobytes(), expected, speakers=range(a.channels))
                reader.reset()
                with self.assertRaises(ooa.Error) as error:
                    list(reader.decode(units[:2]))
                self.assertEqual(error.exception.status_name, 'truncated')
            # Discarding an entire AU still carries its FD overlap and
            # metadata fragments into the audible transition.
            data = mhas(config, units[0]) + packet(17, b'\xa4\0') + packet(2, units[1]) + packet(2, units[2])
            with library.mpegh_reader(hoa=True, bed=True, metadata_at_end=True) as reader:
                first, hidden, last = reader.decode([data])
                self.assertIsNone(hidden.scene())
                self.assertEqual((first.pcm, last.start_sample, last.pcm), (a.pcm, N, c.pcm))

    def test_m1_speakers_objects_and_field(self):
        require_object_hoa()
        from mpegh_oam_render import reference
        # Table 16 M1 uses sixteen coded channels. Four vector transports
        # and four virtual speakers expand to nine second-order components.
        expected = mixed.m1_reference(preroll=True)
        matrix = ear_projection('five_one', 2)
        direct = list(reference([s[:8] for s in expected], 2, range(6)))
        start, end = 219, 37
        plain = trimmed(start, end, *mixed.m1(order=0, preroll=True))
        with library.mpegh_reader(objects=True) as reader:
            dry = list(reader.decode([plain]))
        for position, lengths in ((0, False), (5, True), (None, False)):
            data = trimmed(start, end, *mixed.m1(position=position, lengths=lengths, preroll=True))
            with self.subTest(hoa_position=position), library.mpegh_reader(objects=True, hoa=True) as reader:
                blocks = list(reader.decode(data[i:i+7] for i in range(0, len(data), 7)))
                self.assertEqual([(b.channels, b.frames, b.hoa_order) for b in blocks],
                                 [(17, N-start, 2), (17, N-end, 2)])
                pcm = b''.join(b.pcm.tobytes() for b in blocks)
                bed.compare('M1', pcm, expected[start:-end], speakers=range(17))
                for b, d in zip(blocks, dry):
                    self.assertEqual((b.speakers, b.object_count, b.object_updates), (bed.LAYOUTS[6], 2, d.object_updates))
                    self.assertEqual([u.signal_index for u in b.object_updates], [6, 7])
                    scene, prefix = b.scene(), d.scene()
                    self.assertEqual((scene.signal_ids[:8], scene.planes[:8], scene.updates),
                                     (prefix.signal_ids, prefix.planes, prefix.updates))
                    self.assertEqual(len(set(scene.signal_ids)), 17)
                    self.assertEqual([c.acn for c in scene.elements[-1].hoa_components], list(range(9)))
        if library.capabilities()['scene_render']:
            with library.renderer('5.1', sample_rate=48000) as renderer:
                for block in blocks:
                    out = renderer.process(block.scene())
                    self.assertEqual((out.start_sample, out.delay_samples), (block.start_sample, 0))
                    for ch, plane in enumerate(out.planes):
                        for i, x in enumerate(plane, block.start_sample + start):
                            field = sum(g*y for g, y in zip(matrix[ch], expected[i][8:]))
                            self.assertAlmostEqual(x, direct[i][ch] + field, delta=1e-6)

    def test_object_hoa_groups_and_completion(self):
        require_object_hoa()
        cfg, units = mixed.segmented()
        options = dict(objects=True, spread=True, separate_beds=True, metadata_at_end=True, input_mode='access_unit')
        with library.mpegh_reader(hoa=True, raw_config=cfg, **options) as reader:
            actual = list(reader.decode(units))
            reader.reset()
            with self.assertRaises(ooa.Error) as error:
                list(reader.decode(units[:-1]))  # HOA is complete, XY is still open.
            self.assertEqual(error.exception.status_name, 'truncated')
            reader.reset()
            plain = list(reader.decode(mixed.segmented(split=False)[1]))
        with library.mpegh_reader(hoa=True, raw_config=cfg, **options) as reader:
            with self.assertRaises(ooa.Error) as error:
                list(reader.decode(mixed.segmented(missing=True)[1]))
            self.assertEqual(error.exception.status_name, 'unsupported')  # Reuse applies only to OAM.
        cfg_dry, units_dry = mixed.segmented(omit_field=True)
        with library.mpegh_reader(raw_config=cfg_dry, **options) as reader:
            dry = list(reader.decode(units_dry))
        bed.compare('two beds + XY + Z + HOA', b''.join(b.pcm.tobytes() for b in actual),
                    mixed.segmented_reference(), speakers=range(9))
        for a, b, d in zip(actual, plain, dry):
            self.assertEqual((a.pcm, a.object_updates), (b.pcm, b.object_updates))
            self.assertEqual((a.bed_group_starts, a.object_uniform_spreads), ((0, 1), (True, True, False)))
            self.assertEqual([(u.signal_index, u.begin_sample) for u in a.object_updates],
                             [(2, 0), (3, 0), (4, 0), (2, 512), (3, 512)])
            self.assertEqual((a.object_updates, a.scene().planes[:5]), (d.object_updates, d.scene().planes))
            self.assertEqual(len(set(a.scene().signal_ids)), 9)
        self.assertEqual([b.object_updates[-1].last.azimuth for b in actual], [-15, -15, -15, -60])
        # Discard the entire AU containing the end of the field update.
        data = mhas(cfg, *units[:2]) + packet(17, b'\xa4\0') + packet(2, units[2]) + packet(2, units[3])
        with library.mpegh_reader(objects=True, spread=True, hoa=True, separate_beds=True,
                                   metadata_at_end=True) as reader:
            _, _, hidden, last = reader.decode([data])
            self.assertIsNone(hidden.scene())
            self.assertEqual((last.start_sample, last.pcm, last.object_updates),
                             (2*N, actual[-1].pcm, actual[-1].object_updates))

    def test_object_hoa_entry(self):
        require_object_hoa()
        # HOA precedes the bed. At a live entry only the OAM payload
        # from the embedded AU must match the preceding trajectory.
        cfg, (first, next_au) = mixed.m1(position=0, preroll=True, inherit=True)
        with library.mpegh_reader(objects=True, hoa=True, input_mode='access_unit', raw_config=cfg) as reader:
            cold, live, moved = reader.decode([first, first, next_au])
            self.assertEqual((cold.pcm, cold.object_updates), (live.pcm, live.object_updates))
            self.assertEqual(moved.object_updates[0].last.azimuth, -30.)
            reader.reset()
            with self.assertRaises(ooa.Error) as mismatch:
                list(reader.decode([first, next_au, first]))
            self.assertEqual(mismatch.exception.status_name, 'unsupported')

    def test_object_hoa_limits(self):
        require_object_hoa()
        cfg, units = mixed.m1(bed_layout=0, order=3, delay=False)
        with library.mpegh_reader(objects=True, hoa=True, input_mode='access_unit', raw_config=cfg) as reader:
            a, b = reader.decode(units)
            self.assertEqual((a.bed_channels, a.speakers, a.object_count, a.channels), (0, (), 2, 18))
            bed.compare('objects+HOA', (a.pcm+b.pcm).tobytes(), mixed.m1_reference(bed_layout=0, order=3),
                        speakers=range(18))
        for invalid in (hoa.config(beds=(2,)), oam.config(True), mixed.m1(level=12)[0],
                        mixed.m1(level=0x12)[0], mixed.m1(position=8)[0]):
            with self.subTest(config=invalid.hex()), self.assertRaises(ooa.Error) as error:
                library.mpegh_reader(objects=True, hoa=True, input_mode='access_unit', raw_config=invalid)
            self.assertEqual(error.exception.status_name, 'unsupported')

    def test_object_hoa_full_width(self):
        require_object_hoa()
        # All 28 metadata elements have independent segment state. Only
        # the final core signal expands into 16 output components.
        cfg, units, expected = mixed.full_width()
        with library.mpegh_reader(objects=True, hoa=True, metadata_at_end=True) as reader:
            block, = reader.decode([mhas(cfg, *units)])
        self.assertEqual((block.channels, block.object_count, block.hoa_order), (43, 27, 3))
        self.assertEqual([(u.signal_index, u.last.azimuth) for u in block.object_updates],
                         [(i, 1.5*(i-13)) for i in range(27)])
        bed.compare('LC4', block.pcm.tobytes(), expected, speakers=range(43))
        with self.assertRaises(ooa.Error) as error:
            library.mpegh_reader(objects=True, hoa=True, input_mode='access_unit', raw_config=mixed.full_width(28)[0])
        self.assertEqual(error.exception.status_name, 'unsupported')

    def test_transport_packing_and_gain_history(self):
        expected = hoa.reference()
        for sequence in ('PSS', 'SSSS', 'PP'):
            config = hoa.config(sequence=sequence, default=len(FIRST))
            frames = hoa.frames(sequence=sequence, use_default=True)
            with self.subTest(sequence=sequence), raw(config) as reader:
                blocks = list(reader.decode(frames))
                self.assertEqual(len(blocks), 2)
                for i, block in enumerate(blocks):
                    self.assertEqual((block.access_unit, block.start_sample, block.independent), (i, i*N, not i))
                    self.check_block(block, expected[i*N:(i+1)*N])
                reader.reset()
                with self.assertRaises(ooa.Error) as failed:
                    reader.push(frames[1])
                self.assertEqual(failed.exception.status_name, 'unsupported')
                reader.reset(epoch=0)
                self.assertEqual(list(reader.decode(frames, preroll=1)), blocks[1:])

        # A larger maximum adds one bit to each absolute exponent. The second
        # AU replaces the previous endpoints even though its spectra are dependent.
        first = hoa.metadata(hoa.START, *hoa.FIRST, maximum=7)
        second = hoa.metadata((0, 3, 0, 2), *hoa.SECOND, maximum=7)
        with raw(hoa.config(hoa=hoa.descriptor(maximum=7))) as reader:
            a, b = reader.decode((hoa.au(0, first), hoa.au(1, second)))
            self.check_block(a, expected[:N])
            self.check_block(b, [tuple(x * .5 for x in row) for row in expected[N:]])

    def test_channel_lengths_after_hoa(self):
        # The extension is measured in bytes. The pair and two single
        # elements that follow have individual bit limits.
        cfg = hoa.config(lengths=True)
        frames = []
        for i, md in enumerate((FIRST, DELTA)):
            core = ''.join(element(bed.audio_bits(4, i, sequence=kind, frequencies=f))
                           for kind, f in zip('PSS', ((4, 5), (6,), (7,))))
            frames.append(align(str(1-i) + '10' + f'{len(md):08b}' + bits(md) + core))
        with raw(cfg) as reader:
            a, b = reader.decode(frames)
        expected = hoa.reference()
        self.check_block(a, expected[:N])
        self.check_block(b, expected[N:])

    def test_higher_order_gain_history(self):
        require_higher()
        for order in (2, 3):
            # E=3 uses three bits for order 2 and four bits for order 3.
            # Cross the width boundary in the opposite direction on pre-roll.
            for preroll, maximum in ((False, 3), (True, 4 if order == 2 else 2)):
                cfg = higher.config(order, maximum=maximum, preroll=preroll)
                frames = higher.frames(order, maximum=maximum, preroll=preroll)
                expected = higher.reference(order, preroll=preroll)
                with self.subTest(order=order, preroll=preroll), raw(cfg) as reader:
                    a, b = reader.decode(frames)
                    self.assertEqual((a.preroll_count, b.preroll_count, b.start_sample), (int(preroll), 0, N))
                    self.check_block(a, expected[:N], order)
                    self.check_block(b, expected[N:], order)
                    reader.reset(epoch=0)
                    self.assertEqual(list(reader.decode(frames, preroll=1)), [b])

    def test_escaped_element_count(self):
        require_higher()
        expected = higher.reference(3)
        # With the HOA extension these have 16 and 17 elements respectively.
        for sequence in ('S'*14 + 'P', 'S'*16):
            with self.subTest(sequence=sequence), raw(higher.config(3, sequence=sequence)) as reader:
                a, b = reader.decode(higher.frames(3, sequence=sequence))
                self.check_block(a, expected[:N], 3)
                self.check_block(b, expected[N:], 3)

    def test_variable_ambient_without_direction_nodes(self):
        if not library.capabilities().get('mpegh_fd_hoa_variable'):
            self.skipTest('requires variable ambient transports')
        for order in (2, 3):
            field, cfg, frames, expected = variable_ambience(order)
            with self.subTest(order=order), raw(cfg) as reader:
                blocks = list(reader.decode(frames))
                self.assertEqual(len(blocks), 3)
                for i, block in enumerate(blocks):
                    self.check_block(block, expected[i*N:(i+1)*N], order)
                reader.reset()
                reader.push(frames[0])
                with self.assertRaises(ooa.Error) as error:
                    reader.push(field.frame(False, (direction(901), EMPTY)))
                self.assertEqual(error.exception.status_name, 'corrupt')
                if not library.capabilities().get('mpegh_fd_hoa_directions'):
                    reader.reset()
                    reader.push(frames[0])
                    with self.assertRaises(ooa.Error) as error:
                        reader.push(field.frame(False, (direction(7), EMPTY)))
                    self.assertEqual(error.exception.status_name, 'unsupported')
                    reader.reset(epoch=0)
                    self.assertEqual(list(reader.decode(frames, preroll=1)), blocks[1:])

    def test_higher_order_limits(self):
        require_higher()
        for order in (2, 3):
            sequence = higher.SEQUENCE[order]
            # Level 4 has room for both the short and long groups. This
            # isolates the mismatch with (order+1)^2 transport slots.
            short = sequence[1:]
            caps = library.capabilities()
            if not (caps.get('mpegh_fd_hoa_directions') or caps.get('mpegh_fd_hoa_vectors')):
                with self.assertRaises(ooa.Error):
                    raw(higher.config(order, minimum=order-1))
            for options in (dict(level=9+order, prediction=1), dict(level=14, sequence=short),
                            dict(level=14, sequence=sequence+'S'),
                            dict(pred=1), dict(param=1), dict(vector=3), dict(length=3)):
                with self.subTest(order=order, options=options), self.assertRaises(ooa.Error):
                    raw(higher.config(order, **options))
        with self.assertRaises(ooa.Error) as error:
            raw(higher.config(2, prediction=3))
        self.assertEqual(error.exception.status_name, 'corrupt')
        with self.assertRaises(ooa.Error) as error:
            raw(higher.config(4, level=14, sequence='P'*12 + 'S'))
        self.assertEqual(error.exception.status_name, 'unsupported')

    def test_higher_order_last_slot(self):
        require_higher()
        for order in (2, 3):
            start, first, second = higher.gains(order)
            # Exceed each endpoint on the last slot, or truncate the
            # dependent payload after a valid independent access unit.
            for exponent, delta in ((-order-2, 1), (3, -1)):
                bad = higher.metadata(order, (*start[:-1], exponent), (*first[:-1], delta))
                with self.subTest(order=order, exponent=exponent), raw(higher.config(order)) as reader, \
                        self.assertRaises(ooa.Error) as error:
                    reader.push(higher.au(order, 0, bad))
                self.assertEqual(error.exception.status_name, 'unsupported')
            a, _ = higher.frames(order)
            bad = higher.metadata(order, None, second)[:-1]
            with raw(higher.config(order)) as reader, self.assertRaises(ooa.Error) as error:
                list(reader.decode((a, higher.au(order, 1, bad))))
            self.assertEqual(error.exception.status_name, 'corrupt')
            d = error.exception.diagnostic
            self.assertEqual((d['access_unit'], d['byte'], d['sample']), (1, len(a), N))

    def test_pre_roll_and_truncation(self):
        with raw(hoa.config(preroll=True)) as reader:
            a, b = reader.decode(hoa.frames(preroll=True))
        self.assertEqual((a.preroll_count, b.preroll_count), (1, 0))
        primed = hoa.reference(preroll=True)
        self.check_block(a, primed[:N])
        self.check_block(b, primed[N:])

        # A hidden first AU still advances the FD overlap and all four exponents.
        expected = hoa.reference()
        for head in (319, N):
            data = trimmed(head, 79)
            with library.mpegh_reader(hoa=True) as reader:
                a, b = reader.decode(data[i:i+1] for i in range(len(data)))
            self.assertEqual((a.trim_start, b.trim_end, b.start_sample), (head, 79, N-head))
            self.check_block(a, expected[head:N])
            self.check_block(b, expected[N:-79])
            if head == N:
                self.assertIsNone(a.scene())

    def test_fill_element(self):
        # libmpeghe closes every frame with an ID_EXT_ELE_FILL after the
        # core elements. Its payload carries no state, so the decoded
        # field equals the stream without it.
        expected = hoa.reference()
        first, second = FIRST, DELTA
        pattern = b'\xa5'
        cases = (
            (hoa.fill_element(), (pattern * 3, b'')),
            (hoa.fill_element(), (False, pattern * 300)),
            (hoa.fill_element(default=2), ((pattern * 2,), False)),
            (hoa.fill_element(default=256), ((pattern * 256,), pattern * 255)),
        )
        for fill, payloads in cases:
            config = hoa.config(fill=fill)
            frames = [hoa.au(i, meta, fill=f) for i, (meta, f) in enumerate(zip((first, second), payloads))]
            with self.subTest(fill=fill, payloads=[p if isinstance(p, bool) else len(p) for p in payloads]), \
                    raw(config) as reader:
                blocks = list(reader.decode(frames))
                self.assertEqual(len(blocks), 2)
                for i, block in enumerate(blocks):
                    self.check_block(block, expected[i*N:(i+1)*N])
        # Place the fill between HOA and its first transport CPE in MHAS.
        config = hoa.config(fill=hoa.fill_element(), fill_first=True)
        data = (SYNC + packet(1, config) + packet(2, hoa.au(0, first, fill=pattern, fill_first=True))
                + packet(2, hoa.au(1, second, fill=False, fill_first=True)))
        with library.mpegh_reader(hoa=True) as reader:
            blocks = list(reader.decode(data[i:i+1] for i in range(len(data))))
        self.assertEqual(len(blocks), 2)
        for i, block in enumerate(blocks):
            self.check_block(block, expected[i*N:(i+1)*N])

        # FILL has no configuration bytes or segmentation mode.
        with_config = '11' '0000' '0001' '00' + bits(pattern)
        for invalid in (hoa.fill_element(fragmented=True), with_config):
            with self.subTest(fill=invalid):
                with self.assertRaises(ooa.Error) as error:
                    raw(hoa.config(fill=invalid))
                self.assertEqual(error.exception.status_name, 'corrupt')

    def test_invalid_fill_length(self):
        expected = hoa.reference()[N:]
        first = hoa.au(0, FIRST, fill=False)
        valid = hoa.au(1, DELTA, fill=b'')
        # An explicit zero is distinct from a reference to a missing default.
        for default, bad in ((0, hoa.au(1, DELTA, fill=(b'',))),
                             (2, hoa.au(1, DELTA, fill=(b'x',))),
                             (0, hoa.au(1, DELTA, fill=b'x' * 4)[:-2])):
            config = hoa.config(fill=hoa.fill_element(default=default))
            with self.subTest(default=default, length=len(bad)), raw(config) as reader:
                with self.assertRaises(ooa.Error) as error:
                    list(reader.decode([first, bad]))
                self.assertEqual(error.exception.status_name, 'corrupt')
                d = error.exception.diagnostic
                self.assertEqual((d['access_unit'], d['byte'], d['sample']), (1, len(first), N))
                reader.reset()
                _, recovered = reader.decode([first, valid])
                self.check_block(recovered, expected)

    def test_profile_limits(self):
        for cfg in (bed.config(4), oam.config(True), hoa.config(last=True),
                    hoa.config(sequence='PSF'), hoa.config(sequence='PS'), hoa.config(sequence='PSSS')):
            with self.subTest(config=cfg.hex()), self.assertRaises(ooa.Error):
                raw(cfg)
        for options in (dict(order=2), dict(minimum=0), dict(single=False), dict(screen=True),
                        dict(nfc=True), dict(phase=True), dict(pred=1), dict(param=1), dict(length=3)):
            with self.subTest(options=options), self.assertRaises(ooa.Error):
                raw(hoa.config(hoa=hoa.descriptor(**options)))
        for descriptor in (hoa.descriptor()[:-1], hoa.descriptor() + b'\0'):
            with self.assertRaises(ooa.Error) as error:
                raw(hoa.config(hoa=descriptor))
            self.assertEqual(error.exception.status_name, 'corrupt')

    def test_metadata_segments(self):
        # The two segment flags precede the payload. Their bits are
        # excluded from both the default and the explicit byte lengths.
        config = hoa.config(preroll=True, fragmented=True, default=len(FIRST))
        prior = hoa.au(0, FIRST, prefix='0', segment='11')
        first = hoa.au(0, FIRST, prefix=hoa.roll(prior), use_default=True, segment='11')
        second = hoa.au(1, DELTA, prefix='0', segment='11')
        with raw(config) as reader:
            a, b = reader.decode((first, second))
            self.assertEqual(a.preroll_count, 1)
            expected = hoa.reference(preroll=True)
            self.check_block(a, expected[:N])
            self.check_block(b, expected[N:])
            for flags in ('10', '00', '01'):
                reader.reset()
                with self.subTest(flags=flags), self.assertRaises(ooa.Error) as error:
                    list(reader.decode((first, hoa.au(1, DELTA, prefix='0', segment=flags))))
                self.assertEqual(error.exception.status_name, 'unsupported')
                d = error.exception.diagnostic
                self.assertEqual((d['access_unit'], d['byte'], d['sample']), (1, len(first), N))
            # A complete previous HOA block cannot supply a missing
            # exponent and exception schedule for a dependent frame.
            for payload, status in ((None, 'unsupported'), (b'', 'corrupt')):
                reader.reset()
                reader.push(first)
                with self.subTest(payload=payload), self.assertRaises(ooa.Error) as error:
                    reader.push(hoa.au(1, payload, prefix='0'))
                self.assertEqual(error.exception.status_name, status)
            reader.reset()
            bad = hoa.au(0, FIRST, prefix='0', segment='10')
            with self.assertRaises(ooa.Error) as error:
                reader.push(hoa.au(0, FIRST, prefix=hoa.roll(bad), segment='11'))
            self.assertEqual(error.exception.status_name, 'unsupported')
            self.assertEqual(error.exception.diagnostic['sample'], 0)
            reader.reset()
            with self.assertRaises(ooa.Error) as error:
                reader.push(hoa.au(0, b'', prefix='0'))
            self.assertEqual(error.exception.status_name, 'corrupt')

    def test_fixed_ambient_completion_clock(self):
        if library.abi < (1, 123) or not hasattr(ooa, 'MPEGH_FD_METADATA_AT_END'):
            self.skipTest('completion-AU timing requires ABI 1.123')
        from fixtures.mpegh_fd import reference
        from fixtures.mpegh_history import HISTORY
        from fixtures.mpegh_segments import field
        config, split, plain = field()
        with raw(config) as reader:
            explicit = list(reader.decode(plain))
        # AU 1 must hold all four terminal exponents, including the
        # previous smooth ramps. AU 2 applies both smooth and immediate changes.
        dry = reference([pair for _, pair in HISTORY[:4]])
        hold = ((0,) * 4, (False,) * 4)
        expected = hoa.project([pair * 2 for pair in dry], (hoa.FIRST, hold, hoa.SECOND, hold))
        with library.mpegh_reader(hoa=True, metadata_at_end=True) as reader:
            stream = mhas(config, *split)
            blocks = list(reader.decode(stream[i:i+1] for i in range(len(stream))))
            self.assertEqual(len(blocks), 4)
            for i, block in enumerate(blocks):
                self.assertEqual(block.pcm, explicit[i].pcm)
                self.check_block(block, expected[i*N:(i+1)*N])
            reader.reset()
            with self.assertRaises(ooa.Error) as error:
                list(reader.decode([mhas(config, *split[:2])]))
            self.assertEqual(error.exception.status_name, 'truncated')
            reader.reset()
            # Fully trimming the stop still updates the following exponents.
            cut = mhas(config, *split[:2]) + packet(17, b'\xa4\x00') + packet(2, split[2]) + packet(2, split[3])
            *_, hidden, next_block = reader.decode([cut])
            self.assertEqual((hidden.frames, next_block.start_sample), (0, 2*N))
            self.assertEqual(next_block.pcm, explicit[-1].pcm)

    def test_variable_ambient_fragment(self):
        require_variable_completion()
        from fixtures.mpegh_hoa_vectors import handoff
        from fixtures.mpegh_segments import variable_field
        config, split, plain = variable_field()
        _, _, expected = handoff()
        with raw(config) as reader:
            explicit = list(reader.decode(plain))
            reader.reset()
            with self.assertRaises(ooa.Error) as error:
                list(reader.decode(split))
            self.assertEqual(error.exception.status_name, 'unsupported')
        with library.mpegh_reader(hoa=True, metadata_at_end=True) as reader:
            stream = mhas(config, *split)
            blocks = list(reader.decode(stream[i:i+3] for i in range(0, len(stream), 3)))
            self.assertEqual(len(blocks), len(explicit))
            for i, block in enumerate(blocks):
                self.assertEqual(block.pcm, explicit[i].pcm)
                self.check_block(block, expected[i*N:(i+1)*N], order=2)
            reader.reset()
            # An entirely trimmed completion AU still releases the ambient slot.
            cut = mhas(config, *split[:3]) + packet(17, b'\xa4\0') + packet(2, split[3]) + packet(2, split[4])
            *_, hidden, last = reader.decode([cut])
            self.assertEqual((hidden.frames, last.start_sample, last.pcm), (0, 3*N, explicit[-1].pcm))

    def test_variable_ambient_hold_and_reentry(self):
        require_variable_completion()
        field = VariableField(3, 0, 3)
        cfg = field.config(diff=2, fragmented=True)
        seed = field.metadata(True, (ambient('111', 0), ambient('010', 0)))
        release = field.metadata(False, (RELEASE, HOLD), gains={1: 1})
        change = field.metadata(True, (ambient('000', 1), ambient('110', 0)))
        after = field.metadata(False, (HOLD, RELEASE))
        chunks = [(seed, '11'), (release, '11'), (change[:1], '10'),
                  (change[1:2], '00'), (change[2:], '01'), (after, '11')]
        units = [field.unit(i == 0, payload, segment=flags) for i, (payload, flags) in enumerate(chunks)]
        # The departing ACN 8 falls silent after AU 1. ACN 3 reaches
        # double gain at that boundary and stays there through both holds.
        expected = field.expected([(8, 3), (8, 3), (None, 3), (None, 3), (1, 7), (1, 7)])
        for n in range(N, 4*N):
            row = list(expected[n])
            row[3] /= .75 + .25 * math.cos(math.pi * min(n-N, N-1)/(N-1))
            expected[n] = tuple(row)
        with library.mpegh_reader(hoa=True, input_mode='access_unit', raw_config=cfg,
                                  metadata_at_end=True) as reader:
            blocks = list(reader.decode(units))
            self.assertEqual(len(blocks), len(units))
            for i, block in enumerate(blocks):
                self.check_block(block, expected[i*N:(i+1)*N], order=3)
            reader.reset()
            with self.assertRaises(ooa.Error) as error:
                list(reader.decode(units[:4]))
            self.assertEqual(error.exception.status_name, 'truncated')
            reader.reset()
            # A dependent HOLD cannot resurrect the first slot once
            # its release has completed on the intervening AU.
            invalid = field.metadata(False, (HOLD, HOLD))
            with self.assertRaises(ooa.Error) as error:
                list(reader.decode([*units[:2], field.unit(False, invalid[:1], segment='10'),
                                    field.unit(False, invalid[1:], segment='01')]))
            self.assertEqual((error.exception.status_name, error.exception.diagnostic['sample']), ('corrupt', 3*N))
            reader.reset()
            self.assertEqual([b.pcm for b in reader.decode(units, preroll=4)], [b.pcm for b in blocks[4:]])

    def test_invalid_metadata(self):
        first, _ = hoa.frames()
        # Every independent AU needs absolute exponents, even during continuous playback.
        for bad in (hoa.au(0, DELTA), hoa.au(1, DELTA[:-1]), hoa.au(1, DELTA + b'\0'),
                    hoa.au(1, DELTA[:-1] + bytes([DELTA[-1] | 1]))):
            with self.subTest(au=bad.hex()), raw(hoa.config()) as reader:
                with self.assertRaises(ooa.Error) as error:
                    list(reader.decode((first, bad)))
                self.assertEqual(error.exception.status_name, 'corrupt')
                d = error.exception.diagnostic
                self.assertEqual((d['access_unit'], d['byte'], d['sample']), (1, len(first), N))

        # Both endpoint limits and an overlong unary step.
        for exponent, change in ((-3, 1), (4, -1), (4, 7)):
            payload = hoa.metadata((exponent,)*4, (change,)*4, (False,)*4)
            with raw(hoa.config()) as reader, self.assertRaises(ooa.Error) as error:
                reader.push(hoa.au(0, payload))
            self.assertEqual(error.exception.status_name, 'unsupported')

    def test_speaker_render(self):
        if not library.capabilities()['scene_render']:
            self.skipTest('requires the scene renderer')
        with library.mpegh_reader(hoa=True, epoch=7) as reader:
            frames = [b.scene() for b in reader.decode([trimmed(319, 79)])]
        expected = hoa.reference()[319:-79]
        self.check_render(frames, expected, 1)

    def test_scalar_vector_speakers(self):
        caps = library.capabilities()
        if not (caps.get('mpegh_fd_hoa_vectors') and caps['scene_render']):
            self.skipTest('requires vector decoding and a scene renderer')
        from fixtures.mpegh_hoa_vectors import VectorField, moving
        # The hidden vector determines the initial interpolation of the
        # first audible frame. Deliver directly to the ACN scene adapter.
        for field in (VectorField(2, -1, 2, diff=2), VectorField(3, 1, 6, length=2, time=7, cosine=True)):
            frames, expected = moving(field)
            data = trimmed(N, 79, field.config(), frames[:2])
            with library.mpegh_reader(hoa=True, epoch=7) as reader:
                a, b = reader.decode([data])
            self.assertIsNone(a.scene())
            self.check_render([b.scene()], expected[N:2*N-79], field.order)

    def test_higher_order_hidden_au(self):
        require_higher()
        for order in (2, 3):
            data = trimmed(N, 79, higher.config(order), higher.frames(order))
            with self.subTest(order=order), library.mpegh_reader(hoa=True, epoch=7) as reader:
                a, b = reader.decode(data[i:i+1] for i in range(len(data)))
                self.assertEqual((a.trim_start, b.trim_end, b.start_sample), (N, 79, 0))
                self.assertIsNone(a.scene())
                expected = higher.reference(order)[N:-79]
                self.check_block(b, expected, order)
                if library.capabilities()['scene_render']:
                    self.check_render([b.scene()], expected, order)

    def test_higher_order_binaural(self):
        require_higher()
        if not library.capabilities()['scene_binaural']:
            self.skipTest('requires the scene binaural renderer')
        from ooa.scene import Element, HoaComponent, SceneFrame
        for order in (2, 3):
            # Exercise the actual MPEG-H channel map across an unaligned AU
            # boundary. Render the analytic coefficients as one SN3D scene.
            data = trimmed(317, 79, higher.config(order), higher.frames(order))
            with library.mpegh_reader(hoa=True, epoch=7) as reader:
                a, b = (block.scene() for block in reader.decode([data]))
            rows = higher.reference(order)[317:-79]
            ids = tuple(range(1, (order + 1)**2 + 1))
            components = tuple(HoaComponent(n, m) for n in range(order + 1) for m in range(-n, n + 1))
            field = Element(1, 'hoa', ids, (), hoa_components=components, hoa_normalization='sn3d')
            planes = tuple(array('f', (v / math.sqrt(2*math.isqrt(k) + 1) for v in column))
                           for k, column in enumerate(zip(*rows)))
            reference = SceneFrame(7, 48000, 0, len(rows), (0, len(rows)), ids, planes, (field,))
            for name, size, length in (('oar-direct', 64, 256), ('oar-ambient', 256, 8192)):
                settings = dict(sample_rate=48000, epoch=7, binaural_filters=name, binaural_block_samples=size)
                with self.subTest(order=order, filters=name):
                    with library.renderer('binaural', **settings) as renderer:
                        expected = renderer.process(reference), renderer.drain()
                    with library.renderer('binaural', **settings, cloneable=True) as renderer:
                        head = renderer.process(a)
                        with renderer.clone(8) as copy:
                            rest, tail = renderer.process(b), renderer.drain()
                            self.assertEqual(copy.process(replace(b, epoch=8)).planes, rest.planes)
                            self.assertEqual(copy.drain().planes, tail.planes)
                    self.assertEqual((head.delay_samples, tail.start_sample, tail.sample_count),
                                     (size - 1, len(rows), size + length - 2))
                    for ear in range(2):
                        values = head.planes[ear] + rest.planes[ear] + tail.planes[ear]
                        control = expected[0].planes[ear] + expected[1].planes[ear]
                        self.assertEqual(len(values), len(control))
                        self.assertGreater(max(map(abs, values)), 1e-4)
                        self.assertLess(max(abs(x - y) for x, y in zip(values, control)), 5e-6)

    def check_render(self, frames, expected, order):
        for frame in frames:
            field, = frame.elements
            self.assertEqual((frame.epoch, field.kind, field.hoa_normalization), (7, 'hoa', 'n3d'))
            self.assertEqual(field.signal_ids, frame.signal_ids)
            self.assertEqual([c.acn for c in field.hoa_components], list(range((order+1)**2)))
        for layout, count, name in (('2.0', 2, 'stereo'), ('5.1', 6, 'five_one'), ('7.1', 8, None),
                                    ('5.1.4', 10, 'five_one_four'), ('7.1.4', 12, 'seven_one_four')):
            matrix = ear_projection(name, order) if name and order > 1 else None
            with self.subTest(layout=layout, order=order), library.renderer(layout, sample_rate=48000, epoch=7) as renderer:
                start = 0
                for frame in frames:
                    output = renderer.process(frame)
                    self.assertEqual((output.start_sample, output.sample_count, len(output.planes), output.delay_samples),
                                     (start, frame.sample_count, count, 0))
                    for ch, plane in enumerate(output.planes):
                        if ch == 3:
                            self.assertFalse(any(plane))
                        else:
                            self.assertGreater(max(map(abs, plane)), 1e-4)
                        if matrix:
                            for i, sample in enumerate(plane, start):
                                value = sum(g*x for g, x in zip(matrix[ch], expected[i]))
                                self.assertAlmostEqual(sample, value, delta=1e-6)
                        elif count == 10:
                            # The independent 5.1.4 AllRAD matrix takes SN3D coefficients.
                            w, y, z, x = DECODE[ch]
                            for i, sample in enumerate(plane, start):
                                a, b, c, d = expected[i]
                                value = w*a + (y*b + z*c + x*d) / math.sqrt(3)
                                self.assertAlmostEqual(sample, value, delta=1e-6)
                    start += output.sample_count
                self.assertEqual(start, len(expected))
                self.assertIsNone(renderer.drain())


class HoaCli(ObjectFile):
    def test_m1_and_segmented_exports(self):
        cfg, units = mixed.m1(lengths=True)
        data = mhas(cfg, *units)
        report, pcm = self.decode(data, profile=OBJECTS)
        fields = dict(profile='mpegh_oam_hoa_fd', channels=17, frames=2*N, bed_channels=6,
                      speakers=list(bed.LAYOUTS[6]), object_count=2, hoa_order=2, hoa_channel_order='acn')
        self.assertEqual({k: report[k] for k in fields}, fields)
        bed.compare('M1', pcm, mixed.m1_reference(), speakers=range(17))
        for profile in ('mpegh-oam', MIXED, PROFILE):
            self.decode(data, profile=profile, reject=True)
        cfg, units = mixed.segmented()
        self.decode(mhas(cfg, *units), profile=OBJECTS, reject=True)
        timing = ('--metadata-timing', 'ooa-end')
        self.decode(mhas(cfg, *units[:-1]), *timing, profile=OBJECTS, reject=True)
        report, pcm = self.decode(mhas(cfg, *units), *timing, profile=OBJECTS)
        self.assertEqual((report['bed_group_starts'], report['object_uniform_spreads'], report['metadata_timing']),
                         ([0, 1], [True, True, False], 'ooa-end'))
        bed.compare('segmented', pcm, mixed.segmented_reference(), speakers=range(9))

    def test_object_hoa_movie(self):
        # Cross the AU where the last XY fragment arrives, then repeat the cut.
        for codec in (b'mha1', b'mhm1'):
            bare = codec == b'mha1'
            cfg, units = mixed.segmented(preroll=bare)
            expected = mixed.segmented_reference(preroll=bare)
            if bare:
                boxes = box(b'mhaC', bytes([1, cfg[0], 1, 0, len(cfg)]) + cfg)
            else:
                boxes = b''
                units = [mhas(cfg, units[0]), *(packet(2, au) for au in units[1:])]
            cut = expected[3*N-32:3*N+49]
            for start in (None, 2**37 + 7):
                with self.subTest(codec=codec, start=start):
                    read = (81, (start or 0) + 3*1920 - 60)
                    data, _ = movie(units, [1920]*4, codec, boxes, scale=90000, movie_scale=48000,
                                    sync=[True, False, False, False], start=start, edit_version=1,
                                    edits=[read, (9, -1), read])
                    for mode, rows in ((TRACK, expected), (MOVIE, cut + [(0.,)*9]*9 + cut)):
                        report, pcm = self.decode(data, *mode, '--metadata-timing', 'ooa-end', profile=OBJECTS)
                        self.assertEqual((report['frames'], report['embedded_preroll_units']), (len(rows), int(bare)))
                        bed.compare('mixed movie', pcm, rows, speakers=range(9))

    def check(self, data, expected, *options, embedded=0, order=1):
        report, pcm = self.decode(data, *options, profile=PROFILE)
        count = (order+1)**2
        fields = dict(profile='mpegh_hoa_fd', hoa_order=order, hoa_normalization='n3d', speakers=[],
                      channels=count, sample_rate=48000, frames=len(expected), embedded_preroll_units=embedded,
                      dependent_access_units=1)
        self.assertEqual({k: report[k] for k in fields}, fields)
        bed.compare('HOA', pcm, expected, speakers=[f'ACN {i}' for i in range(count)])
        return report

    def check_mixed(self, data, expected, order, layout, labels, indices, *options, starts=(0,)):
        report, pcm = self.decode(data, *options, profile=MIXED)
        channels = list(labels) + [f'ACN {i}' for i in range((order+1)**2)]
        fields = dict(profile='mpegh_bed_hoa_fd', sample_rate=48000, frames=len(expected), channels=len(channels),
                      cicp_layout=layout, cicp_speakers=list(indices), speakers=list(labels),
                      bed_channels=len(labels), bed_group_starts=list(starts),
                      hoa_order=order, hoa_normalization='n3d', hoa_channel_order='acn')
        self.assertEqual({k: report[k] for k in fields}, fields)
        bed.compare('bed+HOA', pcm, expected, speakers=channels)
        return report

    def test_mixed_groups(self):
        # Two distinct centre signals surround a stereo pair. Preserve
        # each group in the PCM and in the zero-based channel directory.
        cfg = hoa.config(beds=(1, 2, 1), reference=2)
        units = [hoa.au(i, md, prefix=bed.audio_bits(2, i, sequence='SPS', frequencies=(8, 9, 10, 11)))
                 for i, md in enumerate((FIRST, DELTA))]
        data = mhas(cfg, *units)
        expected = [s[4:]+h for s, h in zip(bed.reference(12), hoa.reference())]
        report = self.check_mixed(data, expected[N:], 1, 0, ('C', 'L', 'R', 'C'), (2, 0, 1, 2),
                                  '--preroll', '1', starts=(0, 1, 3))
        self.assertEqual((report['preroll'], report['access_units']), (1, 1))
        for profile in (PROFILE, 'mpegh-fd'):
            self.decode(data, profile=profile, reject=True)
        for option in ('--downmix-layout', '--downmix-id'):
            self.decode(data, option, '2', profile=MIXED, reject=2)
        self.decode(mhas(hoa.config(), *hoa.frames()), profile=MIXED, reject=True)
        self.decode(mhas(bed.config(6), *bed.frames(6)), profile=MIXED, reject=True)
        self.decode(mhas(cfg, units[0], units[1][:-1]), profile=MIXED, reject=True)

    def test_mixed_movie(self):
        # A 7.1.4 bed and all 16 ACNs exercise the maximum LC4 transport
        # count. Repeat a cut straddling two AUs and end with silence.
        indices = (0, 1, 2, 3, 8, 9, 13, 14, 17, 18, 20, 21)
        for codec in (b'mhm1', b'mha1'):
            bare = codec == b'mha1'
            cfg, units, speakers, field = mixed_fixed(19, 3, preroll=bare)
            if bare:
                boxes = box(b'mhaC', bytes([1, cfg[0], 2, 0, len(cfg)]) + cfg)
            else:
                boxes = b''
                units = mhas(cfg, units[0]), packet(2, units[1])
            expected = [s+h for s, h in zip(speakers, field)]
            cut = expected[N-32:N+49]
            edited = cut + [(0.,)*28]*9 + cut + [(0.,)*28]*5
            for start in (None, 2**37 + 1):
                with self.subTest(codec=codec, start=start):
                    read = (81, (start or 0) + 1920 - 60)
                    data, _ = movie(units, [1920, 1920], codec, boxes, scale=90000, movie_scale=48000,
                                    sync=[True, False], start=start, edit_version=1,
                                    edits=[read, (9, -1), read, (5, -1)])
                    report = self.check_mixed(data, edited, 3, 19, bed.LAYOUTS[19], indices, *MOVIE)
                    self.assertEqual((report['decoded_access_units'], report['empty_edit_frames'],
                                      report['embedded_preroll_units']), (2, 14, int(bare)))

    def test_mixed_completion(self):
        cfg, units, speakers, field = mixed_vectors(3)
        data = mhas(cfg, *units)
        option = ('--metadata-timing', 'ooa-end')
        self.decode(data, profile=MIXED, reject=True)
        self.decode(mhas(cfg, *units[:-1]), *option, profile=MIXED, reject=True)
        # A single transport slot expands into all 16 field components.
        expected = [s+h for s, h in zip(speakers, field)]
        report = self.check_mixed(data, expected, 3, 2, ('L', 'R'), (0, 1), *option)
        self.assertEqual(report['metadata_timing'], 'ooa-end')

    def test_variable_ambient_export(self):
        for order in (2, 3):
            field, cfg, frames, expected = variable_ambience(order)
            self.check(trimmed(212, 58, cfg, frames[:2]), expected[212:2*N-58], order=order)
            if not self.directions:
                late = field.frame(False, (direction(7), EMPTY))
                self.decode(mhas(cfg, frames[0], late), profile=PROFILE, reject=True)

    def test_higher_order_export(self):
        for order in (2, 3):
            with self.subTest(order=order):
                data = trimmed(227, 79, higher.config(order), higher.frames(order))
                self.check(data, higher.reference(order)[227:-79], order=order)

    def test_mhas_and_late_error(self):
        cfg = hoa.config()
        first, second = hoa.frames()
        data = mhas(cfg, first, second)
        self.check(data, hoa.reference()[N:], '--preroll', '1')
        self.decode(data, profile='mpegh-fd', reject=True)
        for payload in (None, DELTA[:-1], DELTA + b'\0'):
            self.decode(mhas(cfg, first, hoa.au(1, payload)), profile=PROFILE, reject=True)

    def test_zero_frame_sync_sample(self):
        cfg = hoa.config(preroll=True)
        boxes = box(b'mhaC', bytes([1, cfg[0], 6, 0, len(cfg)]) + cfg)
        entry = hoa.au(0, FIRST, prefix=roll_extension(cfg, prior=None))
        second = hoa.au(1, DELTA, prefix='0')
        expected = hoa.reference()
        # An independent mha1 sync sample needs the extension even when
        # it carries no hidden frames. Its presence adds no PCM or overlap.
        def track(first):
            return movie([first, second], [N, N], b'mha1', boxes, scale=48000, sync=[True, False])[0]

        self.check(track(entry), expected, *TRACK)
        absent = hoa.au(0, FIRST, prefix='0')
        self.decode(track(absent), *TRACK, profile=PROFILE, reject=True)

        # A fragmented mhm1 track carries the configuration in MHAS.
        first = hoa.au(0, FIRST, prefix=roll_extension(prior=None))
        samples = [mhas(cfg, first), packet(2, second)]
        start = 2**37 + 1
        data, _ = movie(samples, [N, N], b'mhm1', b'', scale=48000, start=start,
                        sync=[True, False], edits=[(129, start + N - 59)], edit_version=1)
        self.check(data, expected[N-59:N+70], *MOVIE)

    def test_movie_time(self):
        for codec in (b'mhm1', b'mha1'):
            bare = codec == b'mha1'
            cfg = hoa.config(preroll=bare)
            first, second = hoa.frames(preroll=bare)
            expected = hoa.reference(preroll=bare)
            if bare:
                boxes = box(b'mhaC', bytes([1, cfg[0], 6, 0, len(cfg)]) + cfg)
                ticks = [N, N]
            else:
                boxes = b''
                first = SYNC + packet(1, cfg) + TRIM + packet(2, first)
                second = packet(17, b'\x80\x4f') + packet(2, second)
                ticks = [N-96, N-79]
                expected = expected[96:-79]
            edge = ticks[0]
            # The first sample at or after +11.2 and -30.93 samples
            # from the boundary is at +12 and -30, respectively.
            repeat = expected[edge+12:edge+78]
            edited = repeat + [(0.,)*4]*7 + expected[edge-30:edge+34] + repeat
            deltas = [round(n * 15 / 8) for n in ticks]
            for origin in (None, 2**45 + 7):
                with self.subTest(codec=codec, fragmented=origin is not None):
                    t = (origin or 0) + deltas[0]
                    cuts = [(66, t+21), (7, -1), (64, t-58), (66, t+21)]
                    data, _ = movie([first, second], deltas, codec, boxes, scale=90000, movie_scale=48000,
                                    sync=[True, False], start=origin, edits=cuts, edit_version=1)
                    self.check(data, expected, *TRACK, embedded=int(bare))
                    report = self.check(data, edited, *MOVIE, embedded=int(bare))
                    self.assertEqual((report['decoded_access_units'], report['empty_edit_frames']), (2, 7))


if __name__ == '__main__':
    if sys.argv[1] == '--cli':
        import argparse
        parser = argparse.ArgumentParser()
        parser.add_argument('--cli', required=True)
        parser.add_argument('--directions', type=int, choices=(0, 1), required=True)
        args = parser.parse_args()
        ObjectFile.tool = args.cli
        HoaCli.directions = bool(args.directions)
        suite = 'HoaCli'
    else:
        from python_wrapper_tests import preload_sanitizer
        preload_sanitizer(sys.argv[1])
        sys.path.insert(0, sys.argv[2])
        import ooa
        library = ooa.Library(sys.argv[1])
        suite = 'HoaHost'
    unittest.main(argv=sys.argv[:1], defaultTest=suite)
