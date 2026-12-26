// SPDX-License-Identifier: Apache-2.0
// Render two samples from a left speaker to an explicitly selected stereo layout.
#include <ooa/ooa.h>
#include <stddef.h>
#include <stdio.h>

int main(void) {
    ooa_api_v1 api = {0};
    if (ooa_get_api(OOA_ABI_MAJOR, 1, sizeof(api), &api) != OOA_OK ||
        api.written_size < offsetof(ooa_api_v1, renderer_process) + sizeof(api.renderer_process)) {
        fprintf(stderr, "Rendering requires the OOA C ABI 1.1 entries through renderer_process\n");
        return 1;
    }

    const float pcm[] = {0.5f, -0.25f};
    const uint64_t signal_id = 17;
    const ooa_plane_desc plane = {
        .struct_size = sizeof(plane), .signal_id = signal_id, .samples = pcm, .sample_stride = 1};
    const ooa_speaker left = {.struct_size = sizeof(left), .role = OOA_FRONT_LEFT};
    const ooa_element_desc bed = {.struct_size = sizeof(bed),
                                  .kind = OOA_DIRECT_SPEAKERS,
                                  .element_id = 120,
                                  .signal_ids = &signal_id,
                                  .signal_count = 1,
                                  .speakers = {&left, 1, sizeof(left)}};
    const ooa_frame_desc desc = {.struct_size = sizeof(desc),
                                 .sample_rate = 48000,
                                 .sample_count = 2,
                                 .planes = {&plane, 1, sizeof(plane)},
                                 .elements = {&bed, 1, sizeof(bed)}};
    const ooa_render_config target = {.struct_size = sizeof(target),
                                      .sample_rate = 48000,
                                      .profile = OOA_SCENE_PROFILE,
                                      .layout = OOA_STEREO};

    ooa_frame* frame = NULL;
    ooa_renderer* renderer = NULL;
    ooa_status status = api.frame_create(&desc, &frame);
    if (status == OOA_OK)
        status = api.renderer_create(&target, &renderer);
    if (status == OOA_OK) {
        float left_pcm[2], right_pcm[2];
        float* channels[] = {left_pcm, right_pcm};
        const ooa_audio_buffer out = {sizeof(out), 2, 2, channels, NULL};
        ooa_render_result result = {.struct_size = sizeof(result)};
        status = api.renderer_process(renderer, frame, &out, &result);
        if (status == OOA_OK)
            for (uint32_t i = 0; i < result.output_frames; i++)
                printf("%g %g\n", left_pcm[i], right_pcm[i]);
    }
    api.renderer_destroy(renderer);
    api.frame_release(frame);
    if (status != OOA_OK)
        fprintf(stderr, "Rendering failed: OOA status %d%s\n", (int)status,
                status == OOA_UNSUPPORTED ? " (this SDK needs the scene renderer / libear)" : "");
    return status == OOA_OK ? 0 : 1;
}
