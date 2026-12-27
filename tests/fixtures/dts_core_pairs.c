// SPDX-License-Identifier: Apache-2.0
// Offline Core and HRA reference linked with dcadec 0.2.0. Keep the
// first decoder unchanged and restore the second pair before synthesis.
#include <libdcadec/common.h>
#include <libdcadec/core_decoder.h>
#include <libdcadec/dca_frame.h>
#include <libdcadec/exss_parser.h>

// TS 102 114 C.3.5. Change only the current decoded subbands.
static int restore(int **left, int **right, int bands, int blocks) {
    int active = 0;
    for (int band = 0; band < bands; ++band) {
        for (int n = 0; n < blocks; ++n) {
            const int m = left[band][n], s = right[band][n];
            left[band][n] = m + s;
            right[band][n] = m - s;
            active += m != 0 && s != 0;
        }
    }
    return active;
}

// Count modifications to Core bands and nonzero upper bands separately.
static void write_changes(struct core_decoder *base, struct core_decoder *hd, int first, int count) {
    int changes[8] = {0};
    for (int i = 0; i < count; ++i) {
        const int ch = first + i;
        for (int band = 0; band < 32; ++band) {
            for (int n = 0; n < hd->npcmblocks; ++n) {
                changes[i] += hd->subband_samples[ch][band][n] != base->subband_samples[ch][band][n];
                if (hd->ext_audio_mask & (CSS_X96 | EXSS_X96))
                    changes[i + count] += hd->x96_subband_samples[ch][band + 32][n] != 0;
            }
        }
    }
    fwrite(changes, sizeof(int), 2 * count, stdout);
}

// AMODE 9 with an embedded 7.1 -> 5.1 fold. dcadec skips both
// sum/difference flags when XXCH is present. Keep its synthesis and
// inverse downmix unchanged, including the LFE and both rear channels.
static int mix_reference(struct core_decoder *base, struct core_decoder *hd,
                         struct exss_parser *hra, uint8_t *packet, size_t bytes, int flags) {
    const size_t offset = (hd->frame_size + 3) & ~3;
    if (hd->audio_mode != 9 || offset >= bytes || exss_parse(hra, packet + offset, bytes - offset) ||
        core_parse_exss(hd, packet + offset, flags, hra->assets) ||
        !(hd->ext_audio_mask & EXSS_XXCH) || !hd->xxch_dmix_embedded)
        return 12;
    const int blocks = hd->npcmblocks;
    const int full = hd->xxch_core_mask & ~SPEAKER_MASK_LFE1;
    const int targets = hd->xxch_dmix_mask[0];
    if (hd->xxch_dmix_mask[1] != targets || (targets != full && targets != hd->xxch_core_mask)) return 14;
    fwrite(&hd->xxch_dmix_scale_inv, sizeof(int), 1, stdout);
    fwrite(hd->xxch_dmix_coeff, sizeof(int), targets == full ? 10 : 12, stdout);
    write_changes(base, hd, 1, 4);
    for (int ch = 1; ch <= 3; ch += 2) {
        if (ch == 1 ? hd->sumdiff_front : hd->sumdiff_surround) {
            restore(hd->subband_samples[ch], hd->subband_samples[ch + 1], 32, blocks);
            if (hd->ext_audio_mask & EXSS_X96)
                restore(hd->x96_subband_samples[ch], hd->x96_subband_samples[ch + 1], 64, blocks);
        }
    }
    if (core_filter(hd, flags)) return 13;
    for (int spkr = 0; spkr < SPEAKER_COUNT; ++spkr)
        if (hd->ch_mask & (1u << spkr))
            fwrite(hd->output_samples[spkr], sizeof(int), hd->npcmsamples, stdout);
    return 0;
}

static int compare(struct core_decoder *original, struct core_decoder *before,
                   int flags, struct exss_parser *hra, bool stereo, bool mix) {
    uint32_t size;
    while (fread(&size, sizeof(size), 1, stdin)) {
        _Alignas(16) uint8_t packet[16384 + DCADEC_BUFFER_PADDING] = {0};
        size_t bytes;
        if (size > 16384 || fread(packet, 1, size, stdin) != size ||
            dcadec_frame_convert_bitstream(packet, &bytes, packet, size) < 0)
            return 1;
        if (core_parse(original, packet, bytes, flags, NULL) || core_parse(before, packet, bytes, flags, NULL))
            return 2;
        if (mix) {
            int result = mix_reference(original, before, hra, packet, bytes, flags);
            if (result) return result;
            continue;
        }
        const int blocks = before->npcmblocks;
        if ((blocks != 16 && !(stereo && blocks == 32)) || (before->audio_mode != 2 && before->audio_mode != 3) ||
            before->sumdiff_front || before->sumdiff_surround)
            return 3;
        if (stereo) {
            // Count actual XBR changes before synthesis. Decode the first
            // copy's extensions while the second still holds the Core alone.
            const size_t offset = (before->frame_size + 3) & ~3;
            struct exss_asset *asset = NULL;
            if (offset < bytes) {
                if (exss_parse(hra, packet + offset, bytes - offset) || hra->nassets != 1) return 9;
                asset = hra->assets;
            }
            if (core_parse_exss(original, packet + offset, flags, asset) ||
                (original->ch_mask != (SPEAKER_MASK_L | SPEAKER_MASK_R) &&
                 original->ch_mask != (SPEAKER_MASK_L | SPEAKER_MASK_R | SPEAKER_MASK_Lsr | SPEAKER_MASK_Rsr)))
                return 10;
            write_changes(before, original, 0, 2);
            if (core_parse_exss(before, packet + offset, flags, asset)) return 11;
        } else if (hra) {
            const size_t offset = (before->frame_size + 3) & ~3;
            if (offset >= bytes || exss_parse(hra, packet + offset, bytes - offset) ||
                core_parse_exss(original, packet + offset, flags, hra->assets) ||
                core_parse_exss(before, packet + offset, flags, hra->assets) ||
                before->x96_nchannels != 4 ||
                before->ch_mask != (SPEAKER_MASK_L | SPEAKER_MASK_R | SPEAKER_MASK_Lsr | SPEAKER_MASK_Rsr))
                return 5;
            // Each speaker has an active residual above the Core range.
            for (int ch = 0; ch < 4; ++ch) {
                int nonzero = 0;
                for (int n = 0; n < 16; ++n) nonzero += before->x96_subband_samples[ch][32][n] != 0;
                if (!nonzero) return 6;
            }
        }
        int active = 0;
        if (before->audio_mode == 3) {
            active = restore(before->subband_samples[0], before->subband_samples[1], 32, blocks);
            if (before->ext_audio_mask & (CSS_X96 | EXSS_X96))
                restore(before->x96_subband_samples[0], before->x96_subband_samples[1], 64, blocks);
            before->audio_mode = 2;  // Skip the stock post-synthesis transform.
        }
        if (core_filter(original, flags) || core_filter(before, flags)) return 4;
        const size_t count = before->npcmsamples;
        fwrite(&active, sizeof(int), 1, stdout);
        fwrite(original->output_samples[SPEAKER_L], sizeof(int), count, stdout);
        fwrite(original->output_samples[SPEAKER_R], sizeof(int), count, stdout);
        fwrite(before->output_samples[SPEAKER_L], sizeof(int), count, stdout);
        fwrite(before->output_samples[SPEAKER_R], sizeof(int), count, stdout);
        if (hra && (before->ch_mask & SPEAKER_MASK_Lsr)) {
            fwrite(before->output_samples[SPEAKER_Lsr], sizeof(int), count, stdout);
            fwrite(before->output_samples[SPEAKER_Rsr], sizeof(int), count, stdout);
        }
    }
    return ferror(stdin) || ferror(stdout);
}

int main(int argc, char **argv) {
    const bool high = argc == 2 && !strcmp(argv[1], "--hra");
    const bool stereo = argc == 2 && !strcmp(argv[1], "--stereo-hd");
    const bool mix = argc == 2 && !strcmp(argv[1], "--xxch-mix");
    int flags = DCADEC_FLAG_STRICT | DCADEC_FLAG_CORE_BIT_EXACT;
    if (argc == 2 && !strcmp(argv[1], "--double-rate")) flags |= DCADEC_FLAG_CORE_SYNTH_X96;
    else if (argc != 1 && !high && !stereo && !mix) return 7;
    struct core_decoder *original = ta_znew(NULL, struct core_decoder);
    struct core_decoder *before = ta_znew(NULL, struct core_decoder);
    const bool extension = high || stereo || mix;
    struct exss_parser *hra = extension ? ta_znew(NULL, struct exss_parser) : NULL;
    int result = original && before && (!extension || hra)
        ? compare(original, before, flags, hra, stereo, mix) : 8;
    ta_free(hra);
    ta_free(before);
    ta_free(original);
    return result;
}
