// SPDX-License-Identifier: Apache-2.0
// Read the two full-band channels after each libdcaenc v3 conversion.
// The encoder retains both the analysis result and the actual packed indices.
#include <dcaenc.h>
#include <dcaenc_private.h>

void read_stereo_analysis(const struct dcaenc_context_s *frame, int32_t *out) {
    for (int ch = 0; ch < 2; ++ch) {
        for (int band = 0; band < 32; ++band) {
            *out++ = frame->abits[band][ch];
            *out++ = frame->nscale[band][ch];
            for (int i = 0; i < DCAENC_SUBBAND_SAMPLES; ++i)
                *out++ = frame->quantized_samples[i][band][ch];
            for (int i = 0; i < DCAENC_SUBBAND_SAMPLES; ++i)
                *out++ = frame->subband_samples[i][band][ch];
        }
    }
}
