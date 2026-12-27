// SPDX-License-Identifier: Apache-2.0
// Offline reference for dts_core_layouts.py, linked with dcadec 0.2.0.
// Feed untouched 2.1 AUs to two decoders. Keep the first path unchanged.
#include <libdcadec/common.h>
#include <libdcadec/core_decoder.h>
#include <libdcadec/dca_frame.h>

static int compare(struct core_decoder *original, struct core_decoder *before) {
    const int flags = DCADEC_FLAG_STRICT | DCADEC_FLAG_CORE_BIT_EXACT;
    uint32_t size;
    while (fread(&size, sizeof(size), 1, stdin)) {
        _Alignas(16) uint8_t packet[2048 + DCADEC_BUFFER_PADDING] = {0};
        size_t bytes;
        if (size > 2048 || fread(packet, 1, size, stdin) != size ||
            dcadec_frame_convert_bitstream(packet, &bytes, packet, size) < 0)
            return 1;
        if (core_parse(original, packet, bytes, flags, NULL) || core_parse(before, packet, bytes, flags, NULL))
            return 2;
        if (before->npcmblocks != 16 || (before->audio_mode != 2 && before->audio_mode != 3) ||
            before->sumdiff_front || before->sumdiff_surround)
            return 3;

        int active = 0;
        if (before->audio_mode == 3) {
            // TS 102 114 C.3.5. Change only the current decoded subbands.
            for (int band = 0; band < 32; ++band) {
                for (int n = 0; n < 16; ++n) {
                    const int m = before->subband_samples[0][band][n];
                    const int s = before->subband_samples[1][band][n];
                    before->subband_samples[0][band][n] = m + s;
                    before->subband_samples[1][band][n] = m - s;
                    active += m != 0 && s != 0;
                }
            }
            before->audio_mode = 2;  // Skip the stock post-synthesis transform.
        }
        if (core_filter(original, flags) || core_filter(before, flags)) return 4;
        fwrite(&active, sizeof(int), 1, stdout);
        fwrite(original->output_samples[SPEAKER_L], sizeof(int), 512, stdout);
        fwrite(original->output_samples[SPEAKER_R], sizeof(int), 512, stdout);
        fwrite(before->output_samples[SPEAKER_L], sizeof(int), 512, stdout);
        fwrite(before->output_samples[SPEAKER_R], sizeof(int), 512, stdout);
    }
    return ferror(stdin) || ferror(stdout);
}

int main(void) {
    struct core_decoder *original = ta_znew(NULL, struct core_decoder);
    struct core_decoder *before = ta_znew(NULL, struct core_decoder);
    int result = original && before ? compare(original, before) : 5;
    ta_free(before);
    ta_free(original);
    return result;
}
