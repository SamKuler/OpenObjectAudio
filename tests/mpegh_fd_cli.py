# SPDX-License-Identifier: Apache-2.0
"""Check native MPEG-H FD PCM against direct cosine synthesis and authored sample cuts."""
import json
from pathlib import Path
from struct import iter_unpack, pack
import subprocess
import sys
import tempfile
import unittest

from coded_mp4_fixture import movie
from fixtures import mpegh_bed, mpegh_tns
from fixtures.mpegh_downmix import downmix_config, escaped, extensions
from fixtures.mpegh_fd import N, SHORT, VARIABLE, compare, reference
from fixtures.mpegh_history import BOUNDARIES, HISTORY
from fixtures.mpegh_hoa import fill_element
from mpegh_mp4 import (BUFFER, CFG, EARCON_CONFIG, EARCON_INFO, EARCON_LAST, ROLL_CONFIG,
                       ROLL_MHAC, SCENE, STEREO, SYNC, TRIM, append_fragment, earcon_pcm,
                       fixed_earcon, packet, wrap)

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
from verify_mpegh_signal import BINS, align, bits, frame


MIX = ('--earcon-mix', 'ooa-v1')
TRACK = ('--coded-stream', '1')
MOVIE = (*TRACK, '--timeline', 'movie')
GAINS = [(188, 184), (-184, 180), (184, -184)]


def tones(pair):
    return [[(k, 1 if gain > 0 else -1, abs(gain))] for k, gain in zip(BINS, pair)]


# Insert the absent-extension flag after independence and realign the
# 195-bit variable-spectrum AU. The last five bits of the fixture are padding.
PRIOR = align('10' + bits(bytes.fromhex(VARIABLE[0][0]))[1:-5])


def roll_extension(config=b'', prior=PRIOR, crossfade=False):
    # None writes numPreRollFrames=0. Extended config lengths cost an
    # extra nibble, so align the extension before appending the main AU.
    body = escaped(len(config), (4, 4, 8)) + bits(config)
    body += f'{int(crossfade)}00{int(prior is not None)}'
    if prior is not None:
        body += f'{len(prior):016b}' + bits(prior)
    payload = align(body)
    return '10' + f'{len(payload):08b}' + bits(payload)


def initial(config=b'', prior=PRIOR, crossfade=False):
    return frame(GAINS[0], roll_extension(config, prior, crossfade))


def history_with_extension(index, extension='0'):
    au = bits(bytes.fromhex(HISTORY[index][0]))
    return align(au[0] + extension + au[1:BOUNDARIES[index][2]])


class StereoFD(unittest.TestCase):
    def run_file(self, data, *flags, error=0, mode='mpegh-fd'):
        with tempfile.TemporaryDirectory() as tmp:
            source, target = Path(tmp) / 'input', Path(tmp) / 'out.f32le'
            source.write_bytes(data)
            result = subprocess.run([TOOL, 'decode', mode, source, target, *flags],
                                    capture_output=True)
            self.assertEqual(result.returncode, error, result.stderr)
            if error:
                self.assertFalse(target.exists())
                self.assertFalse(result.stdout)
                return
            return json.loads(result.stdout), target.read_bytes()

    def check(self, data, expected, units, *flags):
        info, pcm = self.run_file(data, *flags)
        fields = dict(profile='mpegh_stereo_fd', sample_rate=48000, channels=2,
                      speakers=['L', 'R'], frames=len(expected), access_units=units)
        self.assertEqual({key: info[key] for key in fields}, fields)
        compare(pcm, expected)
        return info

    def test_variable_spectra_and_short_arithmetic_tail(self):
        # Escapes on both coefficients, early stop, unequal band counts and
        # bin 801, interleaved with a three-bit final arithmetic segment.
        sequence = [VARIABLE[0], SHORT, SHORT, VARIABLE[1]]
        raw = SYNC + CFG + BUFFER + b''.join(packet(2, bytes.fromhex(au)) for au, _ in sequence)
        expected = reference([pair for _, pair in sequence])
        self.check(raw, expected, 4)
        info = self.check(raw, expected[2*N:], 2, '--preroll', '2')
        self.assertEqual((info['preroll'], info['embedded_preroll_units']), (2, 0))
        self.run_file(raw, '--preroll', '4', error=1)

    def test_arithmetic_history_and_independent_reentry(self):
        # Re-enter at the seed. Independence resets both arithmetic models
        # but the previous dependent AU still supplies the synthesis tail.
        sequence = HISTORY + HISTORY[:2]
        frames = [packet(2, bytes.fromhex(code)) for code, _ in sequence]
        raw = CFG + b''.join(frames)
        expected = reference([pair for _, pair in sequence])
        self.check(raw, expected, len(sequence))
        self.check(raw, expected[2*N:], len(sequence) - 2, '--preroll', '2')

    def test_dependent_track_samples_and_edits(self):
        spectra = [pair for _, pair in HISTORY]
        for codec in (b'mhm1', b'mha1'):
            bare = codec == b'mha1'
            if bare:
                frames = [history_with_extension(0, roll_extension(ROLL_CONFIG))]
                frames.extend(history_with_extension(i) for i in range(1, len(HISTORY)))
                expected = reference([VARIABLE[0][1], *spectra])[N:]
            else:
                frames = [packet(2, bytes.fromhex(code)) for code, _ in HISTORY]
                frames[0] = CFG + frames[0]
                expected = reference(spectra)
            boxes = ROLL_MHAC if bare else b''
            sync = [True] + [False] * (len(frames) - 1)
            for start in (None, 2**45 + 3):
                with self.subTest(codec=codec, start=start):
                    # Start the movie on the first non-sync sample. Its
                    # history comes from the AU preceding the edit.
                    edits = [(len(expected) - N, (start or 0) + N)]
                    data, _ = wrap(*frames, codec=codec, boxes=boxes, sync=sync,
                                   start=start, edits=edits, edit_version=int(start is not None))
                    self.check(data, expected, len(frames), *TRACK)
                    self.check(data, expected[N:], len(frames) - 1, *MOVIE)
                    bad, _ = wrap(frames[0], frames[1] if bare else CFG + frames[1],
                                  codec=codec, boxes=boxes, start=start)
                    self.run_file(bad, *TRACK, error=1)

    def test_dependent_entry_and_tools(self):
        # Even two arithmetic resets leave a dependent AU without its overlap.
        for index in (1, -1):
            self.run_file(CFG + packet(2, bytes.fromhex(HISTORY[index][0])), error=1)
        prior = history_with_extension(0)
        outer = history_with_extension(1, roll_extension(prior=prior))
        self.run_file(packet(1, ROLL_CONFIG) + packet(2, outer), error=1)

        seed = CFG + packet(2, bytes.fromhex(HISTORY[0][0]))
        dependent = bytes.fromhex(HISTORY[1][0])
        self.run_file(seed + packet(2, dependent[:-1]), error=1)
        # Dependent gain is followed by LTPF, FDP and current alias symmetry.
        payload = bits(dependent)
        for gain in BOUNDARIES[1][:2]:
            for pos in range(gain + 8, gain + 11):
                with self.subTest(bit=pos):
                    bad = align(payload[:pos] + '1' + payload[pos+1:])
                    self.run_file(seed + packet(2, bad), error=1)

    def test_config_scope(self):
        # An explicit CICP 2 group and the inherited layout describe the
        # same two outputs. Exercise the top supported LC level as well.
        cfg = bits(STEREO)
        audio = packet(2, frame(GAINS[0]))
        explicit = align('00001110' + cfg[8:39] + '1' + '00000010' + cfg[40:])
        self.check(packet(1, explicit) + audio, reference([tones(GAINS[0])]), 1)
        # Each configuration has two signals and passes metadata inspection.
        # Two single-channel elements in particular cannot consume a CPE.
        unsupported = dict(dual_mono=cfg[:40] + '00010' + '000000'*2 + '0',
                           delay=cfg[:17] + '1' + cfg[18:],
                           rate_44100=cfg[:8] + '00100' + cfg[13:],
                           lc5='00001111' + cfg[8:], core_tool=cfg[:47] + '1' + cfg[48:])
        for name, data in unsupported.items():
            with self.subTest(name=name):
                self.run_file(packet(1, align(data)) + audio, error=1)

    def test_baseline_stereo_tools(self):
        # Common TNS on L/R, separate TNS and a switch to short windows.
        # AU 3 instead filters the side channel before stereo processing.
        payloads = [packet(2, au) for au in mpegh_tns.FRAMES[:4]]
        valid = b''.join(payloads[:3])
        expected = mpegh_tns.reference(range(3))
        baseline = packet(1, bytes([0x10]) + STEREO[1:])
        self.check(baseline + valid, expected, 3)
        self.run_file(baseline + valid + payloads[3], error=1)
        self.run_file(baseline + packet(2, bytes.fromhex(VARIABLE[0][0])), error=1)  # separate max_sfb
        # LC declaring Baseline compatibility uses the intersection of both profiles.
        def config(data, primary=0x0b):
            cfg = mpegh_bed.config(2, sequence='P', extensions=extensions((7, bits(data))))
            return packet(1, bytes([primary]) + cfg[1:])
        self.check(config(b'\x00\x10') + valid, expected, 3)
        self.check(config(b'\x10\x0b\x10', 0x10) + valid, expected, 3)
        unequal = packet(2, bytes.fromhex(VARIABLE[0][0]))
        self.check(config(b'\x00\x0c') + unequal, reference([VARIABLE[0][1]]), 1)
        self.run_file(config(b'\x10\x0c\x10') + unequal, error=1)
        self.run_file(config(b'\x00\x10') + valid + payloads[3], error=1)
        for invalid in (b'', b'\x01\x10', b'\x10\x10', b'\x00\x10\x11'):
            with self.subTest(invalid=invalid):
                self.run_file(config(invalid) + valid, error=1)
        self.run_file(config(b'\x00\x10', 0x14) + valid, error=1)
        # Nonzero phaseAlignStrength is excluded even for direct bed output.
        phase = downmix_config([], kind=0, passive=False, phase_align=1)
        bed = mpegh_bed.config(2, sequence='P', extensions=extensions((1, phase)))
        self.run_file(packet(1, bytes([0x10]) + bed[1:]) + valid, error=1)

    def test_private_packets_preserve_timing(self):
        trim = packet(17, bytes.fromhex('a020'))
        frame_packet = packet(2, frame(GAINS[0]))
        private = b''.join(packet(kind, CFG, label=17) for kind in (128, 261, 390, 517))
        expected = reference([tones(GAINS[0])])[32:]
        self.check(CFG + trim + private + frame_packet, expected, 1)
        sample = CFG + private + trim + frame_packet + private
        self.check(wrap(sample, ticks=[N-32])[0], expected, 1, *MOVIE)
        for kind in (127, 262, 389):
            self.run_file(CFG + trim + packet(kind, CFG) + frame_packet, error=1)

    def test_earcons_preserve_main_tracks(self):
        # Nonzero stereo earcons flank a dependent CPE. Neither the
        # variable gain nor the label-2049 tail marker changes the dry AU.
        first, second = (packet(2, bytes.fromhex(code)) for code, _ in HISTORY[:2])
        end = packet(17, b'\x80\x4f')
        head = EARCON_INFO + EARCON_CONFIG
        a = head + earcon_pcm(N - 96)
        b = head + EARCON_LAST + earcon_pcm(4, attenuation=44)
        stream = CFG + TRIM + a + first + CFG + end + b + second
        dry = CFG + TRIM + first + CFG + end + second
        baseline = self.run_file(dry)
        self.assertEqual(self.run_file(stream), baseline)
        expected = reference([pair for _, pair in HISTORY[:2]])[96:-79]
        self.check(stream, expected, 2)
        for start in (None, 2**35):
            for before in (True, False):
                samples = [CFG + TRIM + (a + first if before else first + a),
                           end + (b + second if before else second + b)]
                with self.subTest(start=start, before=before):
                    data, _ = wrap(*samples, ticks=[N - 96, N - 79], sync=[True, False], start=start)
                    self.assertEqual(self.run_file(data, *TRACK), baseline)
                    # A coarse clock needs a timing pre-pass. The edit selects
                    # 15 ms inside the dependent AU and keeps the first AU's overlap.
                    data, _ = movie(samples, [19, 20], b'mhm1', b'', scale=1000, start=start,
                                    sync=[True, False], edits=[(15, (start or 0) + 20)],
                                    edit_version=int(start is not None))
                    self.check(data, expected[960:1680], 1, *MOVIE)

    def test_earcon_mix_clock_and_recovery(self):
        # A pre-roll hidden in the first AU supplies spectral history.
        # The fully trimmed third AU consumes no gain transition.
        main = [packet(2, history_with_extension(i, '0' if i else roll_extension(ROLL_CONFIG))) for i in range(6)]
        first = [(-32768+n, 32767-n) for n in range(928)]
        ramp = bits(b''.join(pack('>hh', *v) for v in first))
        data = packet(21, align(f'{1:07b}{37:07b}{5:07b}{24:08b}{928:016b}' + ramp), 2049)
        head = EARCON_INFO + EARCON_CONFIG
        samples = [packet(1, ROLL_CONFIG) + TRIM + head + data + main[0],
                   packet(17, b'\x80\x4f') + head + earcon_pcm(945, 255, '0400f800') + main[1],
                   packet(17, b'\xa4\0') + main[2],
                   head + EARCON_LAST + earcon_pcm(7, 255, '1234abcd') + main[3], main[4], main[5]]
        reference_pcm = reference([VARIABLE[0][1], *(pair for _, pair in HISTORY[:6])])[N:]
        dry = reference_pcm[96:2*N-79] + reference_pcm[3*N:]
        expected = []
        middle = 10 ** (-6/20)
        for block, start, target, cue in (
                (dry[:928], 1, middle, first),
                (dry[928:1873], middle, 0, [(1024, -2048)] * 945),
                (dry[1873:2897], 0, 0, [(4660, -21555)] * 7),
                (dry[2897:3921], 0, 1, []), (dry[3921:], 1, 1, [])):
            for n, row in enumerate(block):
                g = ((len(block) - n) * start + n * target) / len(block)
                side = cue[n] if n < len(cue) else (0, 0)
                expected.append(tuple(x * g + y / 32768 for x, y in zip(row, side)))
        raw = b''.join(samples)
        self.check(raw, dry, 5)
        info, mixed = self.run_file(raw, *MIX)
        compare(mixed, expected)
        self.assertEqual((info['earcon_mix'], info['earcon_sequences'], info['earcon_packets'],
                          info['earcon_source_frames'], info['embedded_preroll_units']),
                         ('ooa-v1', 1, 3, 1880, 1))
        self.assertFalse(any(x for x, in iter_unpack('<f', mixed[1880*8:2897*8])))
        self.assertEqual(self.run_file(raw, *MIX, '--preroll', '3')[1], mixed[1873*8:])

        # The edits repeat a cut spanning an attenuation change, include
        # the short last packet and seek into the release ramp.
        edits = [(43, 19), (7, -1), (1100, 38), (40, 72), (43, 19), (16, -1)]
        edited = b''.join(mixed[t*48*8:(t*48+n)*8] if t != -1 else bytes(n*8) for n, t in edits)
        for start in (None, 2**36+7):
            cuts = [(n, t+(start or 0) if t >= 0 else t) for n, t in edits]
            track, _ = movie(samples, [19, 20, 0, 21, 22, 21], b'mhm1', b'', scale=1000,
                             start=start, sync=[True]+[False]*5, edits=cuts, movie_scale=48000, edit_version=1)
            self.assertEqual(self.run_file(track, *MIX, *TRACK), (info, mixed))
            summary, output = self.run_file(track, *MIX, *MOVIE)
            self.assertEqual(output, edited)
            self.assertEqual((summary['earcon_source_frames'], summary['frames']), (1880, len(edited)//8))

    def test_earcon_mix_across_fragments(self):
        head = EARCON_INFO + EARCON_CONFIG
        first = CFG + head + earcon_pcm(N, 80) + packet(2, frame(GAINS[0]))
        last = CFG + head + EARCON_LAST + earcon_pcm(3, 0) + packet(2, frame(GAINS[1]))
        raw = first + last
        file, _ = wrap(first, start=123, edits=[])
        track, _ = append_fragment(file, last)
        mixed = self.run_file(raw, *MIX)[1]
        self.assertEqual(self.run_file(track, *MIX, *MOVIE)[1], mixed)
        # The second config does not reset the first AU's -20 dB target.
        dry = reference(list(map(tones, GAINS[:2])))
        expected = [(a*(0.1+0.9*n/N) - (n < 3), b*(0.1+0.9*n/N) + (n < 3)*32767/32768)
                    for n, (a, b) in enumerate(dry[N:])]
        compare(mixed[N*8:], expected)

        # The fixed-length equivalent sends 1021 additional stereo pairs.
        # They are outside the audible interval despite their nonzero values.
        fixed = CFG + fixed_earcon(N, 80, '80007fff') + packet(2, frame(GAINS[0]))
        end = CFG + fixed_earcon(N, 0, '80007fff', keep=3) + packet(2, frame(GAINS[1]))
        self.check(fixed + end, dry, 2)
        file, _ = wrap(fixed, start=123, edits=[])
        track, _ = append_fragment(file, end)
        summary, output = self.run_file(track, *MIX, *MOVIE)
        self.assertEqual((summary['earcon_source_frames'], output), (N+3, mixed))
        wrong = CFG + fixed_earcon(2048, 0, '80007fff', keep=3) + packet(2, frame(GAINS[1]))
        self.run_file(wrong, *MIX, error=1)

    def test_earcon_mix_association_and_options(self):
        audio = packet(2, frame(GAINS[0]))
        head = EARCON_INFO + EARCON_CONFIG
        last = head + EARCON_LAST + earcon_pcm(7)
        plain = CFG + audio
        for data, flags in ((plain, ()), (wrap(plain)[0], MOVIE)):
            self.assertEqual(self.run_file(data, *flags, *MIX)[1], self.run_file(data, *flags)[1])
        for bad in (audio + last, TRIM + head + EARCON_LAST + earcon_pcm(N) + audio,
                    head + earcon_pcm(17) + audio + last + audio, packet(17, b'\xa4\0') + last + audio):
            self.run_file(plain + CFG + bad, *MIX, error=1)
        # A post-frame cue in mhm1 cannot attach to a different sample.
        track = wrap(plain + last, plain)[0]
        self.run_file(track, *TRACK, *MIX, error=1)
        self.run_file(wrap(initial(), codec=b'mha1', boxes=ROLL_MHAC)[0], *TRACK, *MIX, error=1)
        self.run_file(plain, '--earcon-mix', 'other', error=2)
        self.run_file(plain, *MIX, *MIX, error=2)
        for mode in ('mpegh-oam', 'mpegh-oam-mae', 'mpegh-hoa', 'mpegh-bed-hoa', 'mpegh-oam-hoa'):
            self.run_file(plain, *MIX, mode=mode, error=2)

    def test_earcon_errors_after_audio(self):
        audio = packet(2, frame(GAINS[0]))
        head = EARCON_INFO + EARCON_CONFIG
        data = earcon_pcm(4)
        last = head + EARCON_LAST + data
        # No late error may leave a partial main-programme file behind.
        for name, suffix in dict(
                no_header=data, no_config=EARCON_INFO + data, interrupted=head + audio,
                no_marker=head + data, no_pcm=head + EARCON_LAST, duplicate=last + last,
                trim=head + packet(17, b'\x80\x01', 2049) + data,
                missing_samples=head + EARCON_LAST + packet(21, bytes.fromhex('02942b000020'), 2049),
                other_label=packet(19, bytes.fromhex('034ab0010ab008'), 2050),
                other_type=packet(22, b'\0', 2049), main_trim=TRIM + last).items():
            with self.subTest(case=name):
                self.run_file(CFG + audio + suffix, error=1)
                # A complete first sample may already have reached the sink.
                data, _ = wrap(CFG + audio, CFG + audio + suffix)
                self.run_file(data, *TRACK, error=1)

    def test_mid_side_masks(self):
        data = bits(frame(GAINS[0]))
        # Band 5 contains the mid coefficient at 20. Band 7 contains side
        # at 31. Alternate a selective mask and a full mask across one overlap.
        partial = align(data[:15] + '01' + '00000100' + data[17:])
        full = align(data[:15] + '10' + data[17:])
        mid, side = tones(GAINS[0])
        expected = reference([(mid, mid + side), (mid + side, mid + [(31, -1, 184)])])
        self.check(CFG + packet(2, partial) + packet(2, full), expected, 2)

    def test_repeated_config_and_truncation(self):
        frames = [CFG + packet(2, frame(g)) for g in GAINS]
        expected = reference(list(map(tones, GAINS)))
        self.check(b''.join(frames), expected, 3)
        # A sync sample at the next fragment repeats the same config.
        data, _ = wrap(*frames[:2], start=241, edits=[])
        self.check(append_fragment(data, frames[2])[0], expected, 3, *TRACK)
        # Drop a whole AU from the middle. Its back half still contributes
        # to the following AU even though its front half emitted no samples.
        hidden = CFG + packet(17, b'\xa4\x00') + packet(2, frame(GAINS[1]))
        self.check(frames[0] + hidden + frames[2], expected[:N] + expected[2*N:], 2)
        self.run_file(hidden, error=1)

    def test_unaligned_preroll_and_movie_edits(self):
        warm = reference([VARIABLE[0][1], *map(tones, GAINS)])[N:]
        for codec in (b'mha1', b'mhm1'):
            bare = codec == b'mha1'
            frames = [initial(ROLL_CONFIG if bare else b''), *(frame(g, '0') for g in GAINS[1:])]
            samples = warm
            ticks = [N, N, N]
            if not bare:
                frames = [SYNC + packet(1, ROLL_CONFIG) + TRIM + packet(2, frames[0]),
                          packet(2, frames[1]), packet(17, b'\x81\x30') + packet(2, frames[2])]
                samples = warm[96:-304]
                ticks = [N - 96, N, N - 304]
                self.check(b''.join(frames), samples, 3)

            # The edits revisit a region in AU 3 and cross the AU 2/3
            # boundary. One tick at 90 kHz represents 8/15 of a sample.
            edge = sum(ticks[:2])
            repeat = samples[edge+23:edge+103]
            edited = ([(0, 0)] * 32 + repeat + samples[edge-120:edge+120]
                      + repeat + [(0, 0)] * 64)
            for start in (None, 2**55 + 13):
                with self.subTest(codec=codec, start=start):
                    cut = (start or 0) + edge
                    edits = [(60, -1), (150, cut + 23), (450, cut - 120), (150, cut + 23), (120, -1)]
                    data, _ = wrap(*frames, codec=codec, boxes=ROLL_MHAC if bare else b'',
                                   ticks=ticks, sync=[True, False, False], start=start,
                                   movie_scale=90000, edit_version=int(start is not None), edits=edits)
                    self.check(data, samples, 3, *TRACK)
                    info = self.check(data, samples[ticks[0]:], 2, *TRACK, '--timeline', 'coded', '--preroll', '1')
                    self.assertEqual((info['preroll'], info['embedded_preroll_units']), (1, 1))
                    info = self.check(data, edited, 2, *MOVIE)
                    self.assertEqual((info['timeline'], info['embedded_preroll_units']), ('movie', 1))
                    self.assertEqual(info['decoded_access_units'], 3)
                    self.assertEqual(info['empty_edit_frames'], 96)

    def test_single_config_preroll_sync_points(self):
        # Sequential decoding must use its own overlap. A distinct embedded
        # pre-roll signal would change the second AU if applied on re-entry.
        cfg = packet(1, ROLL_CONFIG)
        first = cfg + packet(2, initial())
        prior = frame(GAINS[2], '0')
        second = TRIM + packet(2, frame(GAINS[1], roll_extension(prior=prior)))
        third = packet(2, frame(GAINS[2], '0'))
        pcm = reference([VARIABLE[0][1], *map(tones, GAINS)])[N:]
        expected = pcm[:N] + pcm[N+96:]
        for start in (None, 10081):
            origin = start or 0
            data, _ = wrap(first, second, third, start=start, sync=[True, True, False],
                           ticks=[N, N-96, N], edits=[(N, origin + N-1), (128, origin)])
            info = self.check(data, expected, 3, *TRACK)
            self.assertEqual(info['embedded_preroll_units'], 2)
            self.check(data, expected[N-1:2*N-1] + expected[:128], 3, *MOVIE)
            self.check(data, expected[N:], 2, *TRACK, '--preroll', '1')
            mixed, _ = wrap(first, second, first, start=start)
            self.run_file(mixed, *TRACK, error=1)

    def test_rounded_end_does_not_advance_replay(self):
        # An AU ends at 21 1/3 ms. The muxer rounded its duration to 22 ms.
        data, _ = movie([CFG + packet(2, frame(GAINS[0]))], [N], b'mhm1', b'', scale=48000,
                        movie_scale=1000, edits=[(22, 0), (4, -1), (10, 0)])
        pcm = reference([tones(GAINS[0])])
        info = self.check(data, pcm + [(0, 0)] * (26 * 48 - N) + pcm[:480], 1, *MOVIE)
        self.assertEqual(info['empty_edit_frames'], 4 * 48)

    def test_movie_uses_cumulative_media_clock(self):
        # With a 1 kHz media clock the three cumulative endpoints are
        # 19, 41 and 62 ticks after a 96-sample trim of the first AU.
        frames = [CFG + (TRIM if i == 0 else b'') + packet(2, frame(g)) for i, g in enumerate(GAINS)]
        full = reference(list(map(tones, GAINS)))
        pcm = full[96:]
        for origin in (None, 2**45 + 3):
            cuts = [(20, (origin or 0) + 11), (62, origin or 0)]
            data, _ = movie(frames, [19, 22, 21], b'mhm1', b'', scale=1000, start=origin,
                            edits=cuts, edit_version=int(origin is not None))
            self.check(data, pcm[528:1488] + pcm, 3, *MOVIE)
        # The final tick agrees, but the middle AU is one tick early.
        self.run_file(movie(frames, [19, 21, 22], b'mhm1', b'', scale=1000, edits=[])[0], *MOVIE, error=1)
        # At 90 kHz three cropped samples move the first endpoint by 5.625
        # ticks. Later AUs use the residual fraction for rounding.
        trimmed = [CFG + packet(17, bytes.fromhex('a003')) + packet(2, frame(g)) for g in GAINS]
        data, _ = movie(trimmed, [1914, 1915, 1914], b'mhm1', b'', scale=90000,
                        edits=[(64, 0)], movie_scale=1000)
        self.check(data, full[3:N] + full[N+3:2*N] + full[2*N+3:], 3, *MOVIE)

    def test_identity_edit_preserves_subtick_audio(self):
        # At 1 kHz a 10-sample fragment ends at the same rounded tick
        # as it starts. A lone open edit means the complete decoded track.
        first = CFG + packet(17, bytes.fromhex('83f6')) + packet(2, frame(GAINS[0]))
        for edits in ([], [(0, 0)]):
            data, _ = movie([first], [0], b'mhm1', b'', scale=1000, start=101, edits=edits)
            self.check(data, reference([tones(GAINS[0])])[:10], 1, *MOVIE)

    def test_precise_movie_edits_can_select_the_last_partial_media_tick(self):
        first = CFG + packet(2, frame(GAINS[0]))
        pcm = reference([tones(GAINS[0])])
        # The declared 21 ms fall 16 samples short of the actual AU.
        def edited(start, duration):
            return movie([first], [21], b'mhm1', b'', scale=1000,
                         movie_scale=48000, edits=[(duration, start)])[0]
        self.check(edited(0, N), pcm, 1, *MOVIE)
        self.check(edited(21, 16), pcm[-16:], 1, *MOVIE)
        self.run_file(edited(21, 17), *MOVIE, error=1)
        self.run_file(edited(22, 1), *MOVIE, error=1)

    def test_movie_endpoint_after_media_tick_rounding(self):
        # A 90 kHz clock rounds 1021 PCM samples down to 1914 ticks and
        # 1019 up to 1911. The movie can resolve the difference in µs.
        pcm = reference([tones(GAINS[0])])
        for trim, ticks, duration in ((3, 1914, 21271), (5, 1911, 21230)):
            sample = CFG + packet(17, bytes([0xa0, trim])) + packet(2, frame(GAINS[0]))
            for start in (None, 2**45 + 7):
                with self.subTest(trim=trim, start=start):
                    def edited(length):
                        return movie([sample], [ticks], b'mhm1', b'', scale=90000, start=start,
                                     movie_scale=1000000, edits=[(length, start or 0)],
                                     edit_version=int(start is not None))[0]
                    self.check(edited(duration), pcm[trim:], 1, *MOVIE)
                    self.run_file(edited(duration + 1), *MOVIE, error=1)

    def test_subsample_tail_after_media_tick_rounding(self):
        # Tick 1913 lies between the final PCM point and the actual
        # endpoint at 1914.375. A valid empty cut leaves replay intact.
        sample = CFG + packet(17, bytes.fromhex('a003')) + packet(2, frame(GAINS[0]))

        def edited(length):
            return movie([sample], [1914], b'mhm1', b'', scale=90000, movie_scale=1000000,
                         edits=[(21266, 0), (length, 1913), (21266, 0)])[0]
        self.check(edited(16), reference([tones(GAINS[0])])[3:] * 2, 1, *MOVIE)
        self.run_file(edited(17), *MOVIE, error=1)

    def test_fractional_media_start_and_movie_duration(self):
        # The media start is 944 + 8/15 samples. Add the movie duration of
        # 623 + 377/1001 before rounding the endpoint to get [945, 1568).
        origin = 2**55 + 13
        frames = [CFG + packet(2, frame(g)) for g in GAINS[:2]]
        data, _ = movie(frames, [1920, 1920], b'mhm1', b'', scale=90000, start=origin,
                        movie_scale=1001, edits=[(13, origin + 1771)], edit_version=1)
        self.check(data, reference(list(map(tones, GAINS[:2])))[945:1568], 2, *MOVIE)

    def test_fill_after_preroll(self):
        # AudioPreRoll, fill and the stereo CPE. Each AU has its own fill
        # header, including the one carrying the overlap for random access.
        cfg = bits(STEREO)
        preroll = '11' '0011' '0000' '00'
        config = align(cfg[:40] + '00100' + preroll + fill_element(default=1) + cfg[45:])
        prior = frame(GAINS[0], '0' + '11' + bits(b'\xa5'))
        first = frame(GAINS[1], roll_extension(config, prior) + '0')
        second = frame(GAINS[2], '0' + '10' + '00000001' + bits(b'\xa5'))
        prefix = packet(1, config) + packet(2, first)
        report = self.check(prefix + packet(2, second), reference(list(map(tones, GAINS)))[N:], 2)
        self.assertEqual(report['embedded_preroll_units'], 1)
        self.run_file(prefix + packet(2, second[:2]), error=1)

    def test_preroll_rejections(self):
        cfg = packet(1, ROLL_CONFIG)
        first = cfg + packet(2, initial())
        changed = bytes([12]) + ROLL_CONFIG[1:]
        # The outer CPE is complete even when the embedded one is short.
        for au in (initial(prior=PRIOR[:-1]), initial(changed), initial(crossfade=True),
                   initial(changed, prior=None), initial(prior=None, crossfade=True)):
            with self.subTest(au=au.hex()):
                self.run_file(cfg + packet(2, au), error=1)
        self.run_file(first + packet(2, initial(changed)), error=1)
        self.run_file(first + packet(2, initial(crossfade=True)), error=1)
        # A zero count still marks an access point. A dependent main AU
        # cannot carry it, even after a complete independent frame.
        seed = packet(2, history_with_extension(0))
        dependent = history_with_extension(1, roll_extension(prior=None))
        self.run_file(cfg + seed + packet(2, dependent), error=1)

    def test_later_random_access_point_and_cold_entry(self):
        # One second of continuous audio with an IPF every 24 frames.
        # The last AU before the second IPF provides its embedded preroll.
        previous = history_with_extension(0)
        ipf = history_with_extension(0, roll_extension(ROLL_CONFIG, previous))
        sequence = [ipf] + [history_with_extension(1), previous] * 11 + [previous]
        expected = reference([HISTORY[0][1], HISTORY[0][1]] +
                             [HISTORY[i][1] for i in (1, 0) * 11] + [HISTORY[0][1]])[N:]
        config = packet(1, ROLL_CONFIG)
        mhas = config + b''.join(packet(2, x) for x in sequence)
        report = self.check(mhas * 2, expected * 2, 48)
        self.assertEqual((report['embedded_preroll_units'], report['dependent_access_units']), (2, 22))
        movie_input, _ = wrap(*(sequence * 2), codec=b'mha1', boxes=ROLL_MHAC,
                              sync=([True] + [False] * 23) * 2, edits=[(N * 24, N * 24)])
        self.check(movie_input, expected, 24, *MOVIE)
        cold, _ = wrap(*sequence, codec=b'mha1', boxes=ROLL_MHAC, sync=[True] + [False] * 23, edits=[])
        self.assertEqual(self.run_file(movie_input, *MOVIE)[1], self.run_file(cold, *TRACK)[1])

        # A distinct embedded tail discriminates cold and continuous
        # entry. Only the cold decoder should consume that extra AU.
        other = history_with_extension(0, roll_extension(ROLL_CONFIG))
        second = config + packet(2, other)
        self.check(mhas + second, expected + expected[:N], 25)
        self.check(second, reference([VARIABLE[0][1], HISTORY[0][1]])[N:], 1)

    def test_late_decode_error_removes_partial_pcm(self):
        good = bits(frame(GAINS[0]))
        short = bytes.fromhex(SHORT[0])
        first = CFG + packet(2, frame(GAINS[1]))
        bad = dict(stereo_prediction=good[:15] + '11' + good[17:],
                   common_ltpf=good[:17] + '1' + good[18:], alias=good[:27] + '1' + good[28:],
                   bands=good[:8] + '110010' + good[14:], padding=good[:-1] + '1')
        for name, payload in bad.items():
            with self.subTest(name=name):
                self.run_file(first + packet(2, align(payload)), error=1)
        for suffix in (packet(2, short[:-1]), packet(2, short + b'\0'), packet(2, short)[:-1], TRIM,
                       packet(1, bytes([12]) + STEREO[1:]) + packet(2, short),
                       packet(1, STEREO, 2) + packet(2, short, 2),
                       packet(1, STEREO, 17) + packet(2, short, 17)):
            with self.subTest(suffix=suffix.hex()):
                self.run_file(first + suffix, error=1)
        self.run_file(CFG + SCENE + packet(2, short), error=1)

    def test_track_and_timeline_rejections(self):
        first = CFG + packet(2, frame(GAINS[0]))
        data, _ = wrap(first)
        self.run_file(data, '--coded-stream', '0', error=1)
        self.run_file(first, '--timeline', 'movie', error=2)
        self.run_file(data, *MOVIE, '--preroll', '1', error=2)
        self.run_file(wrap(first, ticks=[N - 1])[0], *MOVIE, error=1)
        self.run_file(wrap(first, edits=[(11, N - 10)])[0], *MOVIE, error=1)
        self.run_file(wrap(frame(GAINS[0], '0'), codec=b'mha1', boxes=ROLL_MHAC)[0],
                      *TRACK, error=1)
        # The default edit drops the first AU. A truncated warm-up still
        # invalidates the following overlap in both timelines.
        damaged, _ = wrap(initial()[:-1], frame(GAINS[1], '0'), codec=b'mha1',
                          boxes=ROLL_MHAC, sync=[True, False])
        self.run_file(damaged, *MOVIE, error=1)
        self.run_file(damaged, *TRACK, '--preroll', '1', error=1)


if __name__ == '__main__':
    TOOL = sys.argv.pop(1)
    unittest.main()
